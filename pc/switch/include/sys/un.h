/* libnx has no local sockets: what miniupnpc's minissdpc.c needs to compile (its connect() fails, then it
   searches the network itself) */
#ifndef _SYS_UN_H
#define _SYS_UN_H
#include <sys/socket.h>
struct sockaddr_un { sa_family_t sun_family; char sun_path[108]; };
#endif
