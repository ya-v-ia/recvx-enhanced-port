# Switch 2 build image for the Code: Veronica X port: the ounce devkit
# (https://github.com/ouncebrew/ounce-devkit, built and tagged "ounce-devkit"),
# with drako3d and the tools that build it (drakotools) and the shaders (uam2).
FROM ounce-devkit AS base
RUN apt-get update && apt-get install -y --no-install-recommends \
        bison flex gcc g++ git libclang-dev libdrm-dev libexpat1-dev libzstd-dev zlib1g-dev \
        python3-mako python3-packaging python3-pip python3-yaml pkg-config ninja-build curl && \
    pip3 install --break-system-packages 'meson>=1.7' && \
    rm -rf /var/lib/apt/lists/*

FROM base AS uam2
RUN curl -fsSL https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain 1.98.1
ENV PATH=/root/.cargo/bin:$PATH
RUN cargo install --locked bindgen-cli cbindgen
RUN git clone https://github.com/ouncebrew/uam2 /src/uam2 && \
    git -C /src/uam2 checkout 52555241e19093ba013bf54f9392ac90f6be7849
# spirv-tools only checks SPIR-V input; the port's shaders are GLSL
RUN cd /src/uam2 && meson setup build --prefix=/opt/drako -Dmesa:spirv-tools=disabled && \
    ninja -C build install

FROM base AS drakotools
RUN git clone https://github.com/ouncebrew/drakotools /src/drakotools && \
    git -C /src/drakotools checkout 6569f54518b6cea88ef59c1b9486b3d163d31313 && \
    meson setup /src/drakotools/build /src/drakotools --prefix=/opt/drako && \
    ninja -C /src/drakotools/build install

FROM base
COPY --from=drakotools /opt/drako /opt/drako
COPY --from=uam2 /opt/drako/bin/uam2 /opt/drako/bin/uam2
ENV PATH=/opt/drako/bin:$PATH
RUN git clone https://github.com/ouncebrew/drako3d /src/drako3d && \
    git -C /src/drako3d checkout 7ee3311e7ae37d00ce0a40429d74455b90400a3a && \
    make -C /src/drako3d lib/libdrako3d.a && make -C /src/drako3d lib/libdrako3dd.a && \
    cp -r /src/drako3d/include /src/drako3d/lib "$DEVKITPRO/libounce/"
