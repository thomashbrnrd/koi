// Network, online and shop functions for an offline console: the network is never available, sockets can't be
// opened, there is no network service account, and online-only applets (error viewer, shop) return at once.
// Done at the library level (as hid64.c's applets are), so nifm / bsd / ssl / friends need no IPC services.
#include "../rt64.h"

#define RESULT(module, desc) ((uint32_t)(module) | (uint32_t)(desc) << 9)
#define NIFM_NOT_AVAILABLE RESULT(110, 300)  // (nifm: "network connection unavailable")
#define ACCOUNT_NSA_UNAVAILABLE RESULT(124, 3000)
#define ENETDOWN_NX 50                       // (the Switch's errno numbering follows FreeBSD)

static void ok(Cpu *c) { c->x[0] = 0; }
static void no_network(Cpu *c) { c->x[0] = NIFM_NOT_AVAILABLE; }
static void minus_one(Cpu *c) { c->x[0] = (uint64_t)-1; }

// ---- nn::nifm
HLE_FUNC("_ZN2nn4nifm10InitializeEv", nifm_initialize) { ok(c); }
HLE_FUNC("_ZN2nn4nifm18IsNetworkAvailableEv", nifm_is_network_available) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn4nifm27SubmitNetworkRequestAndWaitEv", nifm_submit_and_wait) { (void)c; }
HLE_FUNC("_ZN2nn4nifm20CancelNetworkRequestEv", nifm_cancel) { (void)c; }
HLE_FUNC("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", nifm_handle_error) { no_network(c); }
HLE_FUNC("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", nifm_proxy) { no_network(c); }
HLE_FUNC("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_ip) { no_network(c); }
HLE_FUNC("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE", nifm_ip2) { no_network(c); }

// ---- nn::socket: initializes, but every socket fails with ENETDOWN
// Event fds work, though, with no socket behind them: gRPC's poll engine (NPLN, Switch 2 Ocarina of Time) wakes itself with
// one and aborts without. Poll sees only those: a read always succeeds (gRPC's EAGAIN is the same to it as an empty read).
#define EFD_BASE 0x4000
#define EFD_MAX 64
static volatile uint64_t efd_count[EFD_MAX];
static volatile uint8_t efd_used[EFD_MAX];
static int efd_index(uint32_t fd) { return fd >= EFD_BASE && fd < EFD_BASE + EFD_MAX && efd_used[fd - EFD_BASE] ? (int)(fd - EFD_BASE) : -1; }

static void socket_close_any(Cpu *c) {
    int i = efd_index((uint32_t)c->x[0]);
    if (i < 0) { minus_one(c); return; }
    efd_used[i] = 0;
    c->x[0] = 0;
}
// int poll(pollfd *, nfds, timeout ms): pollfd is { int fd; short events, revents; }
static void socket_poll_any(Cpu *c) {
    uint64_t fds = c->x[0];
    uint32_t n = (uint32_t)c->x[1];
    int32_t timeout = (int32_t)c->x[2];
    uint64_t end = os_now_ns() + (uint64_t)(timeout < 0 ? 0 : timeout) * 1000000;
    for (;;) {
        int ready = 0;
        for (uint32_t k = 0; k < n; k++) {
            int i = efd_index(LD32(fds + k * 8));
            int on = i >= 0 && efd_count[i] && (LD16(fds + k * 8 + 4) & 1);  // (POLLIN)
            ST16(fds + k * 8 + 6, on ? 1 : 0);
            ready += on;
        }
        if (ready || timeout == 0 || (timeout > 0 && os_now_ns() >= end)) { c->x[0] = (uint64_t)ready; return; }
        os_sleep_ns(1000000);
    }
}
HLE_FUNC("_ZN2nn6socket10InitializeERKNS0_6ConfigE", socket_initialize) { ok(c); }
HLE_FUNC("_ZN2nn6socket10InitializeEPvmmi", socket_initialize_pool) { ok(c); }  // (pool, size, alloc size, concurrency: smo)
HLE_FUNC("_ZN2nn6socket8FinalizeEv", socket_finalize) { ok(c); }
HLE_FUNC("_ZN2nn6socket12GetLastErrnoEv", socket_errno) { c->x[0] = ENETDOWN_NX; }
HLE_FUNC("nnsocketGetLastErrno", socket_errno_c) { c->x[0] = ENETDOWN_NX; }
HLE_FUNC("nnsocketSetLastErrno", socket_set_errno_c) { (void)c; }
HLE_FUNC("_ZN2nn6socket6SocketEiii", socket_socket) { minus_one(c); }
HLE_FUNC("nnsocketSocket", socket_socket_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_", socket_getaddrinfo) {
    if (c->x[3]) ST64(c->x[3], 0);
    c->x[0] = 2;  // EAI_AGAIN ("temporary failure in name resolution")
}
HLE_FUNC("_ZN2nn6socket12FreeAddrInfoEP8addrinfo", socket_freeaddrinfo) { (void)c; }
HLE_FUNC("nnsocketGetHostByNameWithOptions", socket_gethostbyname) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn6socket5CloseEi", socket_close) { socket_close_any(c); }
HLE_FUNC("nnsocketClose", socket_close_c) { socket_close_any(c); }
HLE_FUNC("_ZN2nn6socket7ConnectEiPK8sockaddrj", socket_connect) { minus_one(c); }
HLE_FUNC("nnsocketConnect", socket_connect_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket4BindEiPK8sockaddrj", socket_bind) { minus_one(c); }
HLE_FUNC("nnsocketBind", socket_bind_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket6ListenEii", socket_listen) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket6AcceptEiP8sockaddrPj", socket_accept) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket4PollEP6pollfdmi", socket_poll) { socket_poll_any(c); }
HLE_FUNC("nnsocketPoll", socket_poll_c) { socket_poll_any(c); }
HLE_FUNC("_ZN2nn6socket4RecvEiPvmi", socket_recv) { minus_one(c); }
HLE_FUNC("nnsocketRecv", socket_recv_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj", socket_recvfrom) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket4SendEiPKvmi", socket_send) { minus_one(c); }
HLE_FUNC("nnsocketSend", socket_send_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj", socket_sendto) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket8ShutdownEii", socket_shutdown) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket5FcntlEiiz", socket_fcntl) { minus_one(c); }
HLE_FUNC("nnsocketFcntl", socket_fcntl_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket10GetSockOptEiiiPvPj", socket_getsockopt) { minus_one(c); }
HLE_FUNC("nnsocketGetSockOpt", socket_getsockopt_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket10SetSockOptEiiiPKvj", socket_setsockopt) { minus_one(c); }
HLE_FUNC("nnsocketSetSockOpt", socket_setsockopt_c) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetSockNameEiP8sockaddrPj", socket_getsockname) { minus_one(c); }
HLE_FUNC("nnsocketGetSockName", socket_getsockname_c) { minus_one(c); }
HLE_FUNC("nnsocketGetPeerName", socket_getpeername_c) { minus_one(c); }
HLE_FUNC("nnsocketResolverGetOption", socket_resolver_get) { minus_one(c); }
HLE_FUNC("nnsocketResolverSetOption", socket_resolver_set) { minus_one(c); }
// The typed overloads and the calls an NRO links straight into the SDK (chickenrun's EOS SDK): unlike the ones
// above, they would reach nn::socket's client, which the HLE Initialize never set up (an abort on a null client).
HLE_FUNC("_ZN2nn6socket12GetLastErrorEv", socket_last_error) { c->x[0] = ENETDOWN_NX; }
HLE_FUNC("_ZN2nn6socket7EventFdEmNS0_12EventFdFlagsE", socket_eventfd) {
    for (int i = 0; i < EFD_MAX; i++)
        if (!__atomic_exchange_n(&efd_used[i], 1, __ATOMIC_SEQ_CST)) {
            efd_count[i] = c->x[0];
            c->x[0] = EFD_BASE + (uint64_t)i;
            return;
        }
    minus_one(c);
}
HLE_FUNC("_ZN2nn6socket11EventFdReadEiPm", socket_eventfd_read) {
    int i = efd_index((uint32_t)c->x[0]);
    if (i < 0) { minus_one(c); return; }
    ST64(c->x[1], __atomic_exchange_n(&efd_count[i], 0, __ATOMIC_SEQ_CST));
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn6socket12EventFdWriteEim", socket_eventfd_write) {
    int i = efd_index((uint32_t)c->x[0]);
    if (i < 0) { minus_one(c); return; }
    __atomic_add_fetch(&efd_count[i], c->x[1], __ATOMIC_SEQ_CST);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE", socket_socket_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_", socket_getaddrinfo_t) {
    if (c->x[3]) ST64(c->x[3], 0);
    c->x[0] = 2;  // EAI_AGAIN
}
HLE_FUNC("_ZN2nn6socket12FreeAddrInfoEPNS0_8AddrInfoE", socket_freeaddrinfo_t) { (void)c; }
HLE_FUNC("_ZN2nn6socket7ConnectEiPKNS0_8SockAddrEj", socket_connect_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket5IoctlEijPvm", socket_ioctl) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket5IoctlEiNS0_12IoctlCommandEPvm", socket_ioctl_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetPeerNameEiP8sockaddrPj", socket_getpeername) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetPeerNameEiPNS0_8SockAddrEPj", socket_getpeername_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetSockNameEiPNS0_8SockAddrEPj", socket_getsockname_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket10GetSockOptEiNS0_5LevelENS0_6OptionEPvPj", socket_getsockopt_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket10SetSockOptEiNS0_5LevelENS0_6OptionEPKvj", socket_setsockopt_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket4ReadEiPvm", socket_read) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket5WriteEiPKvm", socket_write) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket4PollEPNS0_6PollFdEmi", socket_poll_t) { socket_poll_any(c); }
HLE_FUNC("_ZN2nn6socket6SelectEiP6fd_setS2_S2_P7timeval", socket_select) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket6SelectEiPNS0_5FdSetES2_S2_PNS0_7TimeValE", socket_select_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket4SendEiPKvmNS0_7MsgFlagE", socket_send_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket6SendToEiPKvmNS0_7MsgFlagEPKNS0_8SockAddrEj", socket_sendto_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket8RecvFromEiPvmNS0_7MsgFlagEPNS0_8SockAddrEPj", socket_recvfrom_t) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket7RecvMsgEiP6msghdri", socket_recvmsg) { minus_one(c); }
HLE_FUNC("_ZN2nn6socket11GetNameInfoEPK8sockaddrjPcjS4_ji", socket_getnameinfo) { c->x[0] = 2; }  // EAI_AGAIN
HLE_FUNC("_ZN2nn4nifm22GetCurrentIpConfigInfoEP7in_addrS2_S2_S2_S2_", nifm_ipconfig) { no_network(c); }

// ---- nn::ssl, nn::nsd, nn::friends: initialize, nothing else works
HLE_FUNC("nnsslInitialize", ssl_initialize) { ok(c); }
HLE_FUNC("nnsslFinalize", ssl_finalize) { ok(c); }
HLE_FUNC("_ZN2nn3ssl7Context6CreateENS1_10SslVersionE", ssl_context_create) { no_network(c); }
HLE_FUNC("nnsslConnectionCreate", ssl_connection_create) { no_network(c); }
HLE_FUNC("_ZN2nn3nsd9ResolveExEPNS0_4FqdnERKS1_", nsd_resolve) { no_network(c); }
HLE_FUNC("_ZN2nn7friends13GetFriendListEPiPNS_7account23NetworkServiceAccountIdEiiRKNS0_12FriendFilterE",
         friends_list) {
    if (c->x[0]) ST32(c->x[0], 0);
    no_network(c);
}

// ---- nn::account: the user exists, but has no network service account
HLE_FUNC("_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE", account_nsa_available) {
    if (c->x[0]) ST8(c->x[0], 0);
    ok(c);
}
HLE_FUNC("_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE", account_ensure_nsa) {
    c->x[0] = ACCOUNT_NSA_UNAVAILABLE;
}
HLE_FUNC("_ZN2nn7account26GetNetworkServiceAccountIdEPNS0_23NetworkServiceAccountIdERKNS0_10UserHandleE",
         account_nsa_id) {
    c->x[0] = ACCOUNT_NSA_UNAVAILABLE;
}

// ---- applets with nothing to show offline
HLE_FUNC("_ZN2nn3err9ShowErrorENS_6ResultE", err_show_result) {
    LOG("[err] ShowError(result %x)\n", (unsigned)c->x[0]);
}
HLE_FUNC("_ZN2nn3err9ShowErrorENS0_9ErrorCodeE", err_show_code) {
    LOG("[err] ShowError(error code %llx)\n", (unsigned long long)c->x[0]);
}
HLE_FUNC("_ZN2nn2ec24ShowShopAddOnContentListEv", ec_show_shop) { (void)c; }
