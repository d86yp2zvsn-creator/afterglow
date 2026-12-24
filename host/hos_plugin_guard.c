/* The plugin's own sockets stay on loopback (host/hos_plugin.c, unless AG_PLUGIN_REAL_NET=1, the owner's knob).
   A plugin talks to the network with host Winsock directly (dusk_plugin: GameNetworkingSockets, linked into the DLL,
   binds its relay link to 0.0.0.0, and a program without a firewall rule then gets a Windows Security Alert). After
   LoadLibrary the import table of the plugin, and of every non-system DLL loaded with it that imports WS2_32, points at
   the wrappers below: a bind to 0.0.0.0 / :: goes to 127.0.0.1 / ::1, any other non-loopback bind, connect or send is
   refused (WSAEADDRNOTAVAIL / WSAENETUNREACH) and a name lookup other than localhost or a numeric address fails, each
   with a log line. Imports are matched by the function's address, so imports by ordinal (ws2_32.lib's) are found too. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1   /* (linux: sendmmsg) */
#endif
#include "hos_plugin.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>

void hos_log(const char *fmt, ...);

typedef int(WSAAPI *BindFn)(SOCKET, const struct sockaddr *, int);
typedef int(WSAAPI *ConnectFn)(SOCKET, const struct sockaddr *, int);
typedef int(WSAAPI *WSAConnectFn)(SOCKET, const struct sockaddr *, int, LPWSABUF, LPWSABUF, LPQOS, LPQOS);
typedef int(WSAAPI *SendToFn)(SOCKET, const char *, int, int, const struct sockaddr *, int);
typedef int(WSAAPI *WSASendToFn)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const struct sockaddr *, int, LPWSAOVERLAPPED,
                                 LPWSAOVERLAPPED_COMPLETION_ROUTINE);
typedef int(WSAAPI *WSASendMsgFn)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
typedef int(WSAAPI *GetAddrInfoFn)(PCSTR, PCSTR, const ADDRINFOA *, PADDRINFOA *);
typedef int(WSAAPI *GetAddrInfoWFn)(PCWSTR, PCWSTR, const ADDRINFOW *, PADDRINFOW *);
typedef struct hostent *(WSAAPI *GetHostByNameFn)(const char *);

static BindFn r_bind;
static ConnectFn r_connect;
static WSAConnectFn r_WSAConnect;
static SendToFn r_sendto;
static WSASendToFn r_WSASendTo;
static WSASendMsgFn r_WSASendMsg;
static GetAddrInfoFn r_getaddrinfo;
static GetAddrInfoWFn r_GetAddrInfoW;
static GetHostByNameFn r_gethostbyname;

enum { SA_LOOP, SA_ANY, SA_OTHER };

static int sa_kind(const struct sockaddr *sa, int len) {
    if (!sa || len < (int)sizeof(sa->sa_family)) return SA_LOOP;
    if (sa->sa_family == AF_INET && len >= (int)sizeof(struct sockaddr_in)) {
        const uint32_t a = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
        return a == 0 ? SA_ANY : (a >> 24) == 127 ? SA_LOOP : SA_OTHER;
    }
    if (sa->sa_family == AF_INET6 && len >= (int)sizeof(struct sockaddr_in6)) {
        const struct in6_addr *a = &((const struct sockaddr_in6 *)sa)->sin6_addr;
        if (IN6_IS_ADDR_UNSPECIFIED(a)) return SA_ANY;
        if (IN6_IS_ADDR_LOOPBACK(a) || (IN6_IS_ADDR_V4MAPPED(a) && a->s6_addr[12] == 127)) return SA_LOOP;
        return SA_OTHER;
    }
    return sa->sa_family == AF_INET || sa->sa_family == AF_INET6 ? SA_OTHER : SA_LOOP;   /* (short: refused) */
}

static void sa_text(const struct sockaddr *sa, char *out, size_t n) {
    char ip[64] = "?";
    unsigned port = 0;
    if (sa && sa->sa_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr, ip, sizeof ip);
        port = ntohs(((const struct sockaddr_in *)sa)->sin_port);
    } else if (sa && sa->sa_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)sa)->sin6_addr, ip, sizeof ip);
        port = ntohs(((const struct sockaddr_in6 *)sa)->sin6_port);
    }
    snprintf(out, n, sa && sa->sa_family == AF_INET6 ? "[%s]:%u" : "%s:%u", ip, port);
}

static volatile LONG s_notes;

static void note(const char *what, const struct sockaddr *sa, const char *verdict) {
    if (InterlockedIncrement(&s_notes) > 64) return;   /* (a refusing loop would flood the log) */
    char t[80];
    sa_text(sa, t, sizeof t);
    hos_log("Plugin guard: %s %s %s", what, t, verdict);
}

static int refuse(int err) {
    WSASetLastError(err);
    return SOCKET_ERROR;
}

static const char *const REFUSED = "refused: not loopback (AG_PLUGIN_REAL_NET=1 is the owner's knob)";

static int WSAAPI g_bind(SOCKET s, const struct sockaddr *sa, int len) {
    const int k = sa_kind(sa, len);
    if (k == SA_OTHER) { note("bind", sa, REFUSED); return refuse(WSAEADDRNOTAVAIL); }
    if (k == SA_LOOP) return r_bind(s, sa, len);
    struct sockaddr_storage to;
    memcpy(&to, sa, len < (int)sizeof to ? len : (int)sizeof to);
    if (sa->sa_family == AF_INET) {
        ((struct sockaddr_in *)&to)->sin_addr.s_addr = hos_loopback_ip();   /* (127.0.0.1, or HOS_LOOPBACK_IP) */
    } else {
        DWORD v6only = 1;
        int n = sizeof v6only;
        getsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&v6only, &n);
        struct in6_addr *a = &((struct sockaddr_in6 *)&to)->sin6_addr;
        memset(a, 0, sizeof *a);
        if (v6only) a->s6_addr[15] = 1;   /* ::1 */
        else a->s6_addr[10] = a->s6_addr[11] = 0xff, a->s6_addr[12] = 127, a->s6_addr[15] = 1;   /* ::ffff:127.0.0.1 */
    }
    char t[80];
    sa_text((const struct sockaddr *)&to, t, sizeof t);
    char v[100];
    snprintf(v, sizeof v, "-> %s", t);
    note("bind", sa, v);
    return r_bind(s, (const struct sockaddr *)&to, len);
}

static int WSAAPI g_connect(SOCKET s, const struct sockaddr *sa, int len) {
    if (sa_kind(sa, len) != SA_LOOP) { note("connect to", sa, REFUSED); return refuse(WSAENETUNREACH); }
    return r_connect(s, sa, len);
}

static int WSAAPI g_WSAConnect(SOCKET s, const struct sockaddr *sa, int len, LPWSABUF a, LPWSABUF b, LPQOS q, LPQOS g) {
    if (sa_kind(sa, len) != SA_LOOP) { note("WSAConnect to", sa, REFUSED); return refuse(WSAENETUNREACH); }
    return r_WSAConnect(s, sa, len, a, b, q, g);
}

static int WSAAPI g_sendto(SOCKET s, const char *buf, int n, int fl, const struct sockaddr *to, int tolen) {
    if (to && sa_kind(to, tolen) != SA_LOOP) { note("sendto", to, REFUSED); return refuse(WSAENETUNREACH); }
    return r_sendto(s, buf, n, fl, to, tolen);
}

static int WSAAPI g_WSASendTo(SOCKET s, LPWSABUF b, DWORD nb, LPDWORD sent, DWORD fl, const struct sockaddr *to, int tolen,
                              LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    if (to && sa_kind(to, tolen) != SA_LOOP) { note("WSASendTo", to, REFUSED); return refuse(WSAENETUNREACH); }
    return r_WSASendTo(s, b, nb, sent, fl, to, tolen, ov, cr);
}

static int WSAAPI g_WSASendMsg(SOCKET s, LPWSAMSG m, DWORD fl, LPDWORD sent, LPWSAOVERLAPPED ov,
                               LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    if (m && m->name && sa_kind(m->name, m->namelen) != SA_LOOP) {
        note("WSASendMsg to", m->name, REFUSED);
        return refuse(WSAENETUNREACH);
    }
    return r_WSASendMsg(s, m, fl, sent, ov, cr);
}

/* a name the lookup may resolve without asking a DNS server: none (passive), localhost, a numeric address */
static int local_name(const char *node) {
    if (!node || !*node || _stricmp(node, "localhost") == 0) return 1;
    struct in6_addr a6;
    struct in_addr a4;
    return inet_pton(AF_INET, node, &a4) == 1 || inet_pton(AF_INET6, node, &a6) == 1;
}

static int name_refused(const char *what, const char *node) {
    if (InterlockedIncrement(&s_notes) <= 64)
        hos_log("Plugin guard: %s \"%.80s\" refused: only localhost or numeric addresses (AG_PLUGIN_REAL_NET=1 is the "
                "owner's knob)", what, node);
    return 1;
}

static int WSAAPI g_getaddrinfo(PCSTR node, PCSTR svc, const ADDRINFOA *hints, PADDRINFOA *res) {
    if (!local_name(node) && name_refused("getaddrinfo", node)) { WSASetLastError(WSAHOST_NOT_FOUND); return EAI_NONAME; }
    return r_getaddrinfo(node, svc, hints, res);
}

static int WSAAPI g_GetAddrInfoW(PCWSTR node, PCWSTR svc, const ADDRINFOW *hints, PADDRINFOW *res) {
    char n8[256] = "";
    if (node) WideCharToMultiByte(CP_UTF8, 0, node, -1, n8, sizeof n8 - 1, NULL, NULL);
    if (node && !local_name(n8) && name_refused("GetAddrInfoW", n8)) { WSASetLastError(WSAHOST_NOT_FOUND); return EAI_NONAME; }
    return r_GetAddrInfoW(node, svc, hints, res);
}

static struct hostent *WSAAPI g_gethostbyname(const char *node) {
    if (!local_name(node) && name_refused("gethostbyname", node)) { WSASetLastError(WSAHOST_NOT_FOUND); return NULL; }
    return r_gethostbyname(node);
}

typedef struct { const char *name; void **real; void *wrap; } Wrap;
static Wrap s_wraps[] = {
    {"bind", (void **)&r_bind, (void *)g_bind},
    {"connect", (void **)&r_connect, (void *)g_connect},
    {"WSAConnect", (void **)&r_WSAConnect, (void *)g_WSAConnect},
    {"sendto", (void **)&r_sendto, (void *)g_sendto},
    {"WSASendTo", (void **)&r_WSASendTo, (void *)g_WSASendTo},
    {"WSASendMsg", (void **)&r_WSASendMsg, (void *)g_WSASendMsg},
    {"getaddrinfo", (void **)&r_getaddrinfo, (void *)g_getaddrinfo},
    {"GetAddrInfoW", (void **)&r_GetAddrInfoW, (void *)g_GetAddrInfoW},
    {"gethostbyname", (void **)&r_gethostbyname, (void *)g_gethostbyname},
};
#define NWRAPS (sizeof s_wraps / sizeof s_wraps[0])

static int resolve(void) {
    static int done;
    if (done) return done > 0;
    HMODULE ws = LoadLibraryA("ws2_32.dll");   /* (the plugin imports it, so it is loaded; this only counts a reference) */
    for (size_t i = 0; ws && i < NWRAPS; i++) *s_wraps[i].real = (void *)GetProcAddress(ws, s_wraps[i].name);
    done = ws && r_bind && r_connect && r_sendto ? 1 : -1;
    return done > 0;
}

/* the WS2_32 imports of one module pointed at the wrappers; returns how many slots changed */
static int patch_module(HMODULE m) {
    BYTE *base = (BYTE *)m;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    const IMAGE_DATA_DIRECTORY d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!d.VirtualAddress) return 0;
    int n = 0;
    for (const IMAGE_IMPORT_DESCRIPTOR *imp = (const IMAGE_IMPORT_DESCRIPTOR *)(base + d.VirtualAddress); imp->Name; imp++) {
        if (_stricmp((const char *)(base + imp->Name), "WS2_32.dll") != 0) continue;
        for (IMAGE_THUNK_DATA *t = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk); t->u1.Function; t++) {
            for (size_t i = 0; i < NWRAPS; i++) {
                if (!*s_wraps[i].real || (void *)(uintptr_t)t->u1.Function != *s_wraps[i].real) continue;
                DWORD old;
                if (!VirtualProtect(&t->u1.Function, sizeof t->u1.Function, PAGE_READWRITE, &old)) break;
                t->u1.Function = (ULONGLONG)(uintptr_t)s_wraps[i].wrap;
                VirtualProtect(&t->u1.Function, sizeof t->u1.Function, old, &old);
                n++;
                break;
            }
        }
    }
    return n;
}

/* the modules loaded when hos_plugin_guard_snapshot ran: those are not touched (the exe, system DLLs) */
#define MAXMODS 1024
static HMODULE s_before[MAXMODS];
static DWORD s_nbefore;

static int list_modules(HMODULE *out, DWORD max) {
    DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), out, max * sizeof *out, &need)) return 0;
    return (int)((need < max * sizeof *out ? need : max * sizeof *out) / sizeof *out);
}

void hos_plugin_guard_snapshot(void) { s_nbefore = (DWORD)list_modules(s_before, MAXMODS); }

static int system_module(HMODULE m) {
    wchar_t path[MAX_PATH], sys[MAX_PATH];
    UINT ns = GetSystemDirectoryW(sys, MAX_PATH);
    if (!GetModuleFileNameW(m, path, MAX_PATH) || !ns) return 0;
    return _wcsnicmp(path, sys, ns) == 0;
}

int hos_plugin_guard(void *plugin_module, char *where, size_t where_n) {
    if (where_n) where[0] = 0;
    if (!resolve()) { hos_log("Plugin guard: ws2_32 functions not found: the plugin's own sockets are NOT guarded"); return -1; }
    static HMODULE mods[MAXMODS];
    const int nm = list_modules(mods, MAXMODS);
    int total = 0;
    for (int i = 0; i < nm; i++) {
        int old = 0;
        for (DWORD j = 0; j < s_nbefore && !old; j++) old = mods[i] == s_before[j];
        if (mods[i] != (HMODULE)plugin_module && (old || system_module(mods[i]))) continue;
        const int n = patch_module(mods[i]);
        if (n > 0) {
            wchar_t p[MAX_PATH];
            char p8[MAX_PATH] = "?";
            if (GetModuleFileNameW(mods[i], p, MAX_PATH)) WideCharToMultiByte(CP_UTF8, 0, p, -1, p8, sizeof p8, NULL, NULL);
            const char *leaf = strrchr(p8, '\\');
            const size_t used = strlen(where);
            if (used + 2 < where_n)
                snprintf(where + used, where_n - used, "%s%s %d", used ? ", " : "", leaf ? leaf + 1 : p8, n);
            total += n;
        }
    }
    hos_plugin_guard_snapshot();   /* (a second call looks only at modules loaded since) */
    return total;
}
#elif defined(__linux__)
/* (linux) The same with the plugin's own table of outside functions (its GOT): the socket calls of glibc it holds are
   replaced after dlopen. Libraries it loads later (the sound server's client) are the system's and are left alone. */
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <link.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

void hos_log(const char *fmt, ...);

enum { SA_LOOP, SA_ANY, SA_OTHER };
static int sa_kind(const struct sockaddr *sa, socklen_t len) {
    if (!sa || len < (socklen_t)sizeof sa->sa_family) return SA_LOOP;
    if (sa->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
        const uint32_t a = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
        return a == 0 ? SA_ANY : (a >> 24) == 127 ? SA_LOOP : SA_OTHER;
    }
    if (sa->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct in6_addr *a = &((const struct sockaddr_in6 *)sa)->sin6_addr;
        if (IN6_IS_ADDR_UNSPECIFIED(a)) return SA_ANY;
        return IN6_IS_ADDR_LOOPBACK(a) || (IN6_IS_ADDR_V4MAPPED(a) && a->s6_addr[12] == 127) ? SA_LOOP : SA_OTHER;
    }
    return sa->sa_family == AF_INET || sa->sa_family == AF_INET6 ? SA_OTHER : SA_LOOP;   /* (local sockets) */
}

static int s_notes;
static int may_note(void) { return __atomic_fetch_add(&s_notes, 1, __ATOMIC_RELAXED) < 64; }
static int refuse(const char *what, const struct sockaddr *sa, int err) {
    if (may_note()) {
        char ip[64] = "?";
        const int six = sa->sa_family == AF_INET6;
        inet_ntop(sa->sa_family, six ? (const void *)&((const struct sockaddr_in6 *)sa)->sin6_addr
                                     : (const void *)&((const struct sockaddr_in *)sa)->sin_addr, ip, sizeof ip);
        hos_log("Plugin guard: %s [%s]:%u refused: not loopback (AG_PLUGIN_REAL_NET=1 is the owner's knob)", what, ip,
                ntohs(((const struct sockaddr_in *)sa)->sin_port));   /* (the port is at the same place in both) */
    }
    errno = err;
    return -1;
}

static int g_bind(int s, const struct sockaddr *sa, socklen_t len) {
    const int k = sa_kind(sa, len);
    if (k == SA_OTHER) return refuse("bind", sa, EADDRNOTAVAIL);
    if (k == SA_LOOP) return bind(s, sa, len);
    struct sockaddr_storage to;
    memcpy(&to, sa, len < sizeof to ? len : sizeof to);
    if (sa->sa_family == AF_INET) {
        ((struct sockaddr_in *)&to)->sin_addr.s_addr = hos_loopback_ip();   /* (127.0.0.1, or HOS_LOOPBACK_IP) */
    } else {
        int v6only = 1;
        socklen_t n = sizeof v6only;
        getsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, &n);
        struct in6_addr *a = &((struct sockaddr_in6 *)&to)->sin6_addr;
        memset(a, 0, sizeof *a);
        if (v6only) a->s6_addr[15] = 1;   /* ::1 */
        else a->s6_addr[10] = a->s6_addr[11] = 0xff, a->s6_addr[12] = 127, a->s6_addr[15] = 1;   /* ::ffff:127.0.0.1 */
    }
    if (may_note()) hos_log("Plugin guard: bind to any address, port %u -> loopback", ntohs(((const struct sockaddr_in *)sa)->sin_port));
    return bind(s, (const struct sockaddr *)&to, len);
}
static int g_connect(int s, const struct sockaddr *sa, socklen_t len) {
    return sa_kind(sa, len) != SA_LOOP ? refuse("connect to", sa, ENETUNREACH) : connect(s, sa, len);
}
static ssize_t g_sendto(int s, const void *b, size_t n, int fl, const struct sockaddr *to, socklen_t len) {
    return sa_kind(to, len) != SA_LOOP ? refuse("sendto", to, ENETUNREACH) : sendto(s, b, n, fl, to, len);
}
static ssize_t g_sendmsg(int s, const struct msghdr *m, int fl) {
    if (m && sa_kind(m->msg_name, m->msg_namelen) != SA_LOOP) return refuse("sendmsg to", m->msg_name, ENETUNREACH);
    return sendmsg(s, m, fl);
}
static int g_sendmmsg(int s, struct mmsghdr *v, unsigned n, int fl) {
    for (unsigned i = 0; v && i < n; i++)
        if (sa_kind(v[i].msg_hdr.msg_name, v[i].msg_hdr.msg_namelen) != SA_LOOP)
            return refuse("sendmmsg to", v[i].msg_hdr.msg_name, ENETUNREACH);
    return sendmmsg(s, v, n, fl);
}
/* a name the lookup may resolve without asking a DNS server: none (passive), localhost, a numeric address */
static int name_ok(const char *what, const char *node) {
    unsigned char a[16];
    if (!node || !*node || !strcasecmp(node, "localhost") || inet_pton(AF_INET, node, a) == 1 || inet_pton(AF_INET6, node, a) == 1) return 1;
    if (may_note())
        hos_log("Plugin guard: %s \"%.80s\" refused: only localhost or numeric addresses (AG_PLUGIN_REAL_NET=1 is the "
                "owner's knob)", what, node);
    return 0;
}
static int g_getaddrinfo(const char *node, const char *svc, const struct addrinfo *hints, struct addrinfo **res) {
    return name_ok("getaddrinfo", node) ? getaddrinfo(node, svc, hints, res) : EAI_NONAME;
}
static struct hostent *g_gethostbyname(const char *node) {
    if (name_ok("gethostbyname", node)) return gethostbyname(node);
    h_errno = HOST_NOT_FOUND;
    return NULL;
}

static const struct { const char *name; void *wrap; } s_wraps[] = {
    {"bind", (void *)g_bind}, {"connect", (void *)g_connect}, {"sendto", (void *)g_sendto}, {"sendmsg", (void *)g_sendmsg},
    {"sendmmsg", (void *)g_sendmmsg}, {"getaddrinfo", (void *)g_getaddrinfo}, {"gethostbyname", (void *)g_gethostbyname},
};

#define MAXOBJ 1024
static ElfW(Addr) s_before[MAXOBJ];
static size_t s_nbefore;
static char s_plug_dir[1024];

static int snap_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size, (void)data;
    if (s_nbefore < MAXOBJ) s_before[s_nbefore++] = info->dlpi_addr;
    return 0;
}

void hos_plugin_guard_snapshot(void) {
    s_nbefore = 0;
    dl_iterate_phdr(snap_cb, NULL);
}

static int patch_dyn(ElfW(Addr) base, const ElfW(Dyn) *dyn, const char *path, char *where, size_t where_n) {
    const ElfW(Sym) *syms = NULL;
    const char *names = NULL;
    const ElfW(Rela) *tab[2] = {0};
    size_t size[2] = {0};
    for (const ElfW(Dyn) *d = dyn; d && d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_SYMTAB) syms = (const ElfW(Sym) *)d->d_un.d_ptr;
        else if (d->d_tag == DT_STRTAB) names = (const char *)d->d_un.d_ptr;
        else if (d->d_tag == DT_RELA) tab[0] = (const ElfW(Rela) *)d->d_un.d_ptr;
        else if (d->d_tag == DT_RELASZ) size[0] = d->d_un.d_val;
        else if (d->d_tag == DT_JMPREL) tab[1] = (const ElfW(Rela) *)d->d_un.d_ptr;
        else if (d->d_tag == DT_PLTRELSZ) size[1] = d->d_un.d_val;
    }
    if (!syms || !names) return -1;
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    int total = 0;
    for (int t = 0; t < 2; t++)
        for (size_t i = 0; tab[t] && i < size[t] / sizeof(ElfW(Rela)); i++) {
            const ElfW(Rela) *r = &tab[t][i];
            const size_t k = ELF64_R_SYM(r->r_info);
            if (!k) continue;
            const char *name = names + syms[k].st_name;
            for (size_t w = 0; w < sizeof s_wraps / sizeof s_wraps[0]; w++) {
                if (strcmp(name, s_wraps[w].name)) continue;
                void **slot = (void **)(base + r->r_offset);
                if (mprotect((void *)((uintptr_t)slot & ~(page - 1)), page, PROT_READ | PROT_WRITE)) {
                    hos_log("Plugin guard: %s could not be replaced: %s", name, strerror(errno));
                    return -1;
                }
                *slot = s_wraps[w].wrap;
                total++;
            }
        }
    if (total > 0 && where_n) {
        const char *leaf = strrchr(path ? path : "", '/');
        const size_t used = strlen(where);
        if (used + 2 < where_n)
            snprintf(where + used, where_n - used, "%s%s %d", used ? ", " : "", leaf ? leaf + 1 : (path ? path : "?"), total);
    }
    return total;
}

struct WalkCtx { ElfW(Addr) skip; char *where; size_t where_n; int total; int err; };
static int walk_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct WalkCtx *c = (struct WalkCtx *)data;
    if (!info->dlpi_name || !*info->dlpi_name || info->dlpi_addr == c->skip) return 0;
    for (size_t i = 0; i < s_nbefore; i++) if (s_before[i] == info->dlpi_addr) return 0;
    const size_t dlen = strlen(s_plug_dir);
    char rbuf[PATH_MAX];
    const char *cand = realpath(info->dlpi_name, rbuf) ? rbuf : info->dlpi_name;
    if (!dlen || strncmp(cand, s_plug_dir, dlen) != 0) return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_DYNAMIC) continue;
        const int n = patch_dyn(info->dlpi_addr, (const ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr),
                                info->dlpi_name, c->where, c->where_n);
        if (n < 0) c->err = 1;
        else c->total += n;
        break;
    }
    return 0;
}

int hos_plugin_guard(void *plugin_module, char *where, size_t where_n) {
    if (where_n) where[0] = 0;
    struct WalkCtx ctx = {0, where, where_n, 0, 0};
    if (plugin_module) {
        const struct link_map *lm = (const struct link_map *)plugin_module;
        ctx.skip = lm->l_addr;
        char rbuf[PATH_MAX];
        const char *full = (lm->l_name && realpath(lm->l_name, rbuf)) ? rbuf : lm->l_name;
        const char *slash = full ? strrchr(full, '/') : NULL;
        if (slash && (size_t)(slash - full + 1) < sizeof s_plug_dir) {
            memcpy(s_plug_dir, full, (size_t)(slash - full + 1));
            s_plug_dir[slash - full + 1] = 0;
        }
        const int n = patch_dyn(lm->l_addr, lm->l_ld, lm->l_name, where, where_n);
        if (n < 0) return -1;
        ctx.total += n;
    }
    if (s_plug_dir[0]) dl_iterate_phdr(walk_cb, &ctx);
    hos_plugin_guard_snapshot();
    return ctx.err ? -1 : ctx.total;
}
#else
void hos_plugin_guard_snapshot(void) {}
int hos_plugin_guard(void *plugin_module, char *where, size_t where_n) {
    (void)plugin_module;
    if (where_n) where[0] = 0;
    return -1;   /* (no import-table guard here: the loader logs that the plugin's own sockets are not guarded) */
}
#endif
