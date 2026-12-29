/* The console's network for co-op (pc/src/net): the socket service, open from start to exit, and what
   the system's network service knows. Apart from the game's files: <switch.h> clashes with their names. */
#include <switch.h>
#include <arpa/inet.h>

static int nifm_ok, sock_ok;

/* 0: no sockets (co-op then says that it cannot open its port) */
int nx_net_start(void)
{
    nifm_ok = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
    sock_ok = R_SUCCEEDED(socketInitializeDefault());
    return sock_ok;
}

/* the last user is gone: before hbmenu goes on */
void nx_net_stop(void)
{
    if (sock_ok) socketExit();
    if (nifm_ok) nifmExit();
    sock_ok = nifm_ok = 0;
}

/* this console's IPv4 address, network byte order; 0 not connected */
unsigned nx_net_ip(void)
{
    u32 ip = 0;
    return nifm_ok && R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) ? ip : 0;
}

/* libnatpmp's getgateway.h, which reads the routing table elsewhere */
int getdefaultgateway(in_addr_t* addr)
{
    u32 ip, mask, gw = 0, dns1, dns2;
    if (!nifm_ok || R_FAILED(nifmGetCurrentIpConfigInfo(&ip, &mask, &gw, &dns1, &dns2)) || !gw) return -1;
    *addr = gw;
    return 0;
}

/* co-op's keys and session numbers: libnx's generator, seeded by the kernel */
void nx_random(void* p, size_t n) { randomGet(p, n); }

/* nx_if.h: one network, without names (only for IPv6 scopes) */
unsigned int if_nametoindex(const char* name) { (void)name; return 0; }
char* if_indextoname(unsigned int index, char* name) { (void)index; (void)name; return NULL; }
