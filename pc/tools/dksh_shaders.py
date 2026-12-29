#!/usr/bin/env python3
"""Compile the renderer's GLSL 3.30 programs (dump_shaders.c) for the Switch 2's GPU.

  dksh_shaders.py DIR OUT.c OUT.bin [--cc CC] [--uam UAM2]

drako3d has no GLSL compiler at run time and uam2 wants explicit interfaces, so each program is
preprocessed and its global declarations rewritten: varyings get matching locations, samplers and
uniform blocks bindings, and the loose uniforms move into one std140 block shared by both stages.
OUT.bin holds the compiled modules and OUT.c what pc/switch/gl_drako.c needs to stand in for
glLinkProgram / glGetUniformLocation: per program the hash of its two texts, its modules and uniforms.
"""
import argparse, concurrent.futures, os, pathlib, re, struct, subprocess, sys

BLOCKS = {'LightSets': 0, 'FogSets': 1}   # gs_gl.c's binding points
SCRATCH = 4 * 0x200                       # what drako3d's queue has by default
LOOSE = 2                                 # the block of loose uniforms (gl_drako.c UBO_LOOSE)
#        base alignment, size (std140)
TYPES = {'float': (4, 4), 'int': (4, 4), 'vec2': (8, 8), 'vec4': (16, 16), 'ivec4': (16, 16)}
KIND = {'float': 0, 'vec2': 0, 'vec4': 0, 'int': 1, 'ivec4': 1, 'sampler2D': 2}


def fnv1a(*texts):
    h = 0xcbf29ce484222325
    for t in texts:
        for b in t + b'\0':
            h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


def statements(src):
    """The top level of preprocessed GLSL: declarations (up to ;) and function definitions (to their })."""
    out, start, depth, i = [], 0, 0, 0
    body = False
    while i < len(src):
        c = src[i]
        if c in '{(':
            if c == '{' and depth == 0:
                body = re.search(r'\)\s*$', src[start:i]) is not None   # a function's, not a block's or array's
            depth += 1
        elif c in '})':
            depth -= 1
            if c == '}' and depth == 0 and body:
                out.append(src[start:i + 1]); start = i + 1; body = False
        elif c == ';' and depth == 0:
            out.append(src[start:i + 1]); start = i + 1
        i += 1
    if src[start:].strip() or depth:
        sys.exit('unbalanced GLSL: ' + src[start:start + 200])
    return [s.strip() for s in out]


def declarators(text):
    for d in text.split(','):
        m = re.fullmatch(r'\s*(\w+)\s*(?:\[\s*(\d+)\s*\])?\s*', d)
        if not m:
            sys.exit('cannot read declaration: ' + text)
        yield m.group(1), int(m.group(2) or 0)


def rewrite(stage, src, outs, uniforms):
    """One stage's text; outs: name -> location (vertex fills it), uniforms: name -> (type, count)."""
    rest = []
    for s in statements(src):
        m = re.fullmatch(r'uniform\s+(\w+)\s+([^{]+);', s, re.S)
        if m:
            for name, n in declarators(m.group(2)):
                if m.group(1) not in KIND:
                    sys.exit(f'uniform type {m.group(1)} of {name} not supported')
                if uniforms.setdefault(name, (m.group(1), n)) != (m.group(1), n):
                    sys.exit(f'uniform {name} differs between the stages')
            continue
        m = re.fullmatch(r'layout\s*\(\s*std140\s*\)\s*uniform\s+(\w+)\s*(\{.*)', s, re.S)
        if m:
            rest.append(f'layout(std140, binding = {BLOCKS[m.group(1)]}) uniform {m.group(1)} {m.group(2)}')
            continue
        m = re.fullmatch(r'((?:flat\s+)?)(in|out)\s+(\w+)\s+(.+);', s, re.S)
        if m:
            for name, n in declarators(m.group(4)):
                if stage == 'vert' and m.group(2) == 'out':
                    loc = outs[name] = outs.get('', 0)
                    outs[''] = loc + max(n, 1)
                elif stage == 'frag' and m.group(2) == 'in':
                    if name not in outs:
                        sys.exit(f'{name} is not written by the vertex shader')
                    loc = outs[name]
                elif stage == 'frag':
                    loc = 0
                else:
                    sys.exit(f'vertex input {name} has no location')
                arr = f'[{n}]' if n else ''
                rest.append(f'layout(location = {loc}) {m.group(1)}{m.group(2)} {m.group(3)} {name}{arr};')
            continue
        rest.append(s)
    return rest


def layout(uniforms):
    """std140 offsets of the loose uniforms, sampler bindings: name -> (kind, offset or binding, count)."""
    at, units, table, members, samplers = 0, 0, {}, [], []
    for name, (t, n) in sorted(uniforms.items()):   # sorted: the same block in both stages
        if t == 'sampler2D':
            if n:
                sys.exit(f'sampler array {name} not supported')
            table[name] = (KIND[t], units, 1)
            samplers.append(f'layout(binding = {units}) uniform sampler2D {name};')
            units += 1
            continue
        align, size = TYPES[t]
        if n:
            if t != 'vec4':
                sys.exit(f'array {name}: only vec4 (std140 pads the others)')
            size = 16 * n
        at = (at + align - 1) & -align
        table[name] = (KIND[t], at, n or 1)
        members.append(f'layout(offset = {at}) {t} {name}{f"[{n}]" if n else ""};')
        at += size
    head = list(samplers)
    if members:
        head.append(f'layout(std140, binding = {LOOSE}) uniform Loose {{\n' + '\n'.join(members) + '\n};')
    return table, (at + 15) & -16, head


def run(cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **kw)
    if r.returncode:
        sys.exit(' '.join(map(str, cmd)) + '\n' + r.stderr.decode(errors='replace'))
    return r.stdout


def build(d, name, cc, uam):
    texts = {s: (d / f'{name}.{s}').read_bytes() for s in ('vert', 'frag')}
    outs, uniforms, parts = {}, {}, {}
    for s in ('vert', 'frag'):
        src = re.sub(rb'^#version.*$', b'', texts[s], flags=re.M)
        src = run([cc, '-E', '-P', '-undef', '-nostdinc', '-x', 'c', '-'], input=src).decode('ascii')
        parts[s] = rewrite(s, src, outs, uniforms)
    table, size, head = layout(uniforms)
    blobs = {}
    for s in ('vert', 'frag'):
        f = d / f'{name}.460.{s}'
        f.write_text('#version 460\n' + '\n'.join(head + parts[s]) + '\n')
        run([uam, '-s', s, '-o', f'{f}.dksh', str(f)])
        blobs[s] = pathlib.Path(f'{f}.dksh').read_bytes()
        if blobs[s][:4] != b'DKSH':
            sys.exit(f'{f}: uam2 wrote no shader module')
        head_at, = struct.unpack_from('<I', blobs[s], 16)   # DkshHeader.programs_off
        scratch, = struct.unpack_from('<I', blobs[s], head_at + 20)   # DkshProgramHeader.per_warp_scratch_sz
        if scratch > SCRATCH:
            sys.exit(f'{f}: needs {scratch} bytes of scratch memory per warp: raise perWarpScratchMemorySize in gl_drako.c')
    return name, fnv1a(texts['vert'], texts['frag']), blobs, table, size


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir', type=pathlib.Path); ap.add_argument('out_c'); ap.add_argument('out_bin')
    ap.add_argument('--cc', default='cc'); ap.add_argument('--uam', default='uam2')
    a = ap.parse_args()
    names = sorted(p.stem for p in a.dir.glob('*.vert') if '.460' not in p.name)
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as ex:
        progs = list(ex.map(lambda n: build(a.dir, n, a.cc, a.uam), names))
    data, seen, uni, rows = bytearray(), {}, [], []
    for name, h, blobs, table, size in progs:
        refs = []
        for s in ('vert', 'frag'):
            b = blobs[s]
            if b not in seen:
                data += bytes(-len(data) % 256)   # DK_SHADER_CODE_ALIGNMENT
                seen[b] = len(data)
                data += b
            refs.append(f'{seen[b]}, {len(b)}')
        ns = sum(1 for k in table.values() if k[0] == 2)
        rows.append(f'    {{ "{name}", 0x{h:016x}ull, {{ {{ {refs[0]} }}, {{ {refs[1]} }} }}, {size}, {ns}, {len(uni)}, {len(table)} }},')
        uni += [f'    {{ "{n}", {k}, {o}, {c} }},   /* {name} */' for n, (k, o, c) in table.items()]
    pathlib.Path(a.out_bin).write_bytes(data)
    pathlib.Path(a.out_c).write_text(
        '/* generated by pc/tools/dksh_shaders.py */\n#include "gl_drako_shaders.h"\n'
        'const DrakoUniform drako_uniforms[] = {\n' + '\n'.join(uni) + '\n};\n'
        'const DrakoProgram drako_programs[] = {\n' + '\n'.join(rows) + '\n};\n'
        f'const int drako_program_count = {len(rows)};\n'
        '__asm__(".section .rodata.drako_shaders,\\"a\\"\\n.balign 256\\n.global drako_shader_data\\ndrako_shader_data:\\n"\n'
        f'        ".incbin \\"{pathlib.Path(a.out_bin).resolve().as_posix()}\\"\\n.previous\\n");\n'
        f'const unsigned drako_shader_data_size = {len(data)};\n')
    print(f'{len(rows)} programs, {len(seen)} modules, {len(data)} bytes')


if __name__ == '__main__':
    main()
