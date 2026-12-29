/* the interface names miniupnpc asks for, which libnx has not (nx_net.c: none) */
#ifndef NX_IF_H
#define NX_IF_H
unsigned int if_nametoindex(const char* name);
char* if_indextoname(unsigned int index, char* name);
#endif
