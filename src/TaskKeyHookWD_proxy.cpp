// SPDX-License-Identifier: LGPL-2.1-or-later
#include <windows.h>

/*
 * Tracer output.  OutputDebugStringA raises DBG_PRINTEXCEPTION_C on every call,
 * which re-enters this module's own VEH while it is already handling a fault --
 * that produced hundreds of self-inflicted access violations and hid the real
 * crash.  Write the bytes straight to a file instead: WriteFile never raises.
 */
static HANDLE g_log;

static DWORD g_log_t0;

__attribute__((optimize("no-tree-loop-distribute-patterns")))
static void LogRaw(const char *s)
{
    DWORD len = 0, written;

    if (!g_log)
        g_log = CreateFileA("Z:\\tmp\\opencode\\ayodance-shim\\shim.log",
                            GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (!g_log || g_log == INVALID_HANDLE_VALUE) return;
    /* Hard budget: a redirect/retry loop once wrote 3.4 GB into /tmp. */
    {
        static DWORD budget = 64u * 1024u * 1024u, used;
        if (used > budget) return;
        while (s[len]) len++;
        if (used + len > budget) len = budget - used;
        used += len;
    }
    {
        char ts[16];
        if (!g_log_t0) g_log_t0 = GetTickCount();
        {
            DWORD v = GetTickCount() - g_log_t0, i;
            char d[10];
            ts[0] = 't';
            ts[1] = '=';
            for (i = 0; i < 7; i++) { d[i] = '0' + (v % 10); v /= 10; }
            for (i = 0; i < 7; i++) ts[2 + i] = d[6 - i];
            ts[9] = ' ';
            WriteFile(g_log, ts, 10, &written, NULL);
        }
    }
    WriteFile(g_log, s, len, &written, NULL);
}

/* Milliseconds since the first log line (same clock as the t= prefix). */
static DWORD LogNowMs(void)
{
    if (!g_log_t0) g_log_t0 = GetTickCount();
    return GetTickCount() - g_log_t0;
}

/* Push everything written so far to disk. WriteFile on Wine is
 * normally unbuffered, but FlushFileBuffers makes the guarantee
 * explicit where the process may die immediately after (heartbeat
 * handling, exit hooks). */
static void FlushLog(void)
{
    if (g_log && g_log != INVALID_HANDLE_VALUE) FlushFileBuffers(g_log);
}

#define OutputDebugStringA LogRaw

/* Release-default feature gate: on unless AYODANCE_NO_<name> is set;
 * AYODANCE_<name>=1 also forces it on. */
static BOOL EnvDefaultOn(const char *on_name, const char *off_name)
{
    char flag[8];
    char off_mangled[64];
    unsigned i;
    if (GetEnvironmentVariableA(on_name, flag, sizeof(flag)))
        return !(flag[0] == '0' && flag[1] == 0);
    for (i = 0; off_name[i] && i < sizeof(off_mangled) - 1; i++)
        off_mangled[i] = off_name[i];
    off_mangled[i] = 0;
    if (GetEnvironmentVariableA(off_mangled, flag, sizeof(flag))) return FALSE;
    return TRUE;
}

/*
 * Proxy for the game's TaskKeyHookWD.dll.
 *
 *  - loads the real module (TaskKeyHookWD_real.dll, beside this file)
 *  - re-exports the two decorated symbols
 *  - frees the d3d9 vtable page the real module patches in place
 *  - logs a module-annotated backtrace for every access violation
 *
 * AYODANCE_NOHOOK=1 skips loading the real module (diagnostic A/B).
 */

typedef USHORT (WINAPI *pfn_capture)(DWORD, DWORD, PVOID *, PDWORD);


static char *Put(char *p, const char *s);
static char *PutHex(char *p, DWORD v);
static void WatchCell(const char *when);
static BOOL ResurrectDeadCs(DWORD cs, DWORD device);
static void LogBytes(const char *tag, DWORD addr, unsigned len);
static void PatchExport(HMODULE module, const char *name, void *replacement);
static void LogGameFrames(const char *tag);
static void LogAuditionStack(const char *tag);
static void InstallCrtExitHook(void);
static void InstallPostQuitIat(void);
static void DiMainthreadFocusCheck(void);
static void DiMainthreadCycle(const char *reason);
static DWORD g_di_game_hwnd;
static DWORD g_di_pump_tid;
static void InstallDinputHooks(void);
static void WriteGameDataDump(void);
static void LogExportName(const char *tag, DWORD addr);
static void Install5940Stub(void);
static void InstallConnectShim(void);
static void InstallFakeXign(void);

static unsigned g_net_logged;

/* Rolling buffer of the most recent NETLOG packet lines. Every
 * packet is mirrored here (in addition to the main log) so the
 * packets just before a heartbeat/exit are guaranteed recoverable:
 * DumpNetRing() snapshots the ring to net-ring.log on heartbeat-stub
 * calls and on exit hooks, independent of the main log's budget. */
#define NET_RING_SLOTS 512
#define NET_RING_LINE 256
static char g_net_ring[NET_RING_SLOTS][NET_RING_LINE];
static unsigned short g_net_ring_len[NET_RING_SLOTS];
static DWORD g_net_ring_tick[NET_RING_SLOTS];
static unsigned g_net_ring_head, g_net_ring_total;

static void NetRingPush(const char *line)
{
    unsigned slot = g_net_ring_head % NET_RING_SLOTS;
    unsigned n = 0, i;

    while (line[n] && n < NET_RING_LINE - 1) n++;
    for (i = 0; i < n; i++) g_net_ring[slot][i] = line[i];
    g_net_ring[slot][n] = '\n';
    g_net_ring_len[slot] = (unsigned short)(n + 1);
    g_net_ring_tick[slot] = LogNowMs();
    g_net_ring_head++;
    g_net_ring_total++;
}

static void DumpNetRing(const char *reason)
{
    HANDLE f;
    DWORD written;
    unsigned shown, start, k;

    if (!g_net_ring_total) return;
    /* FILE_APPEND_DATA + OPEN_ALWAYS: each dump appends a new
     * snapshot instead of overwriting the previous one. */
    f = CreateFileA("Z:\\tmp\\opencode\\ayodance-shim\\net-ring.log",
                    0x0004 /* FILE_APPEND_DATA */,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (!f || f == INVALID_HANDLE_VALUE) return;
    {
        char hdr[256];
        char *p = hdr;
        p = Put(p, "AYODANCE_NETRING dump reason=");
        p = Put(p, reason);
        p = Put(p, " total=");
        p = PutHex(p, g_net_ring_total);
        p = Put(p, " now=");
        p = PutHex(p, LogNowMs());
        *p++ = '\n';
        *p = 0;
        WriteFile(f, hdr, (DWORD)(p - hdr), &written, NULL);
    }
    shown = g_net_ring_total < NET_RING_SLOTS ? g_net_ring_total : NET_RING_SLOTS;
    start = g_net_ring_head - shown;
    for (k = 0; k < shown; k++) {
        unsigned slot = (start + k) % NET_RING_SLOTS;
        DWORD v = g_net_ring_tick[slot];
        char ts[16];
        char d[10];
        unsigned i;
        ts[0] = 't';
        ts[1] = '=';
        for (i = 0; i < 7; i++) { d[i] = (char)('0' + (v % 10)); v /= 10; }
        for (i = 0; i < 7; i++) ts[2 + i] = d[6 - i];
        ts[9] = ' ';
        WriteFile(f, ts, 10, &written, NULL);
        WriteFile(f, g_net_ring[slot], g_net_ring_len[slot], &written, NULL);
    }
    FlushFileBuffers(f);
    CloseHandle(f);
    LogRaw("AYODANCE_SHIM  net ring dumped to net-ring.log\n");
}

typedef struct { ULONG len; char *buf; } WSABUFREC;
typedef int (WINAPI *pfnWsaSend)(UINT_PTR, WSABUFREC *, DWORD, DWORD *, DWORD, void *, void *);
typedef int (WINAPI *pfnWsaRecv)(UINT_PTR, WSABUFREC *, DWORD, DWORD *, DWORD *, void *, void *);

static pfnWsaSend g_realWsaSend;
static pfnWsaRecv g_realWsaRecv;

static void LogNetBufArray(const char *what, UINT_PTR s, WSABUFREC *bufs, DWORD count, DWORD total)
{
    char line[240];
    char *p = line;
    DWORD i;
    int shown = 0;

    g_net_logged++;
    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, what);
    p = Put(p, " sock=");
    p = PutHex(p, (DWORD)s);
    p = Put(p, " bufs=");
    p = PutHex(p, count);
    p = Put(p, " bytes=");
    p = PutHex(p, total);
    p = Put(p, " data=");
    if (bufs && !IsBadReadPtr(bufs, sizeof(WSABUFREC))) {
        for (i = 0; i < count && shown < 150 && p < line + sizeof(line) - 4; i++) {
            ULONG j;
            if (IsBadReadPtr(bufs, sizeof(WSABUFREC))) break;
            if (!bufs[i].buf || IsBadReadPtr(bufs[i].buf, 1)) break;
            for (j = 0; j < bufs[i].len && shown < 48 && p < line + sizeof(line) - 3; j++, shown++) {
                static const char hd[] = "0123456789ABCDEF";
                unsigned char c = (unsigned char)bufs[i].buf[j];
                *p++ = hd[(c >> 4) & 0xF];
                *p++ = hd[c & 0xF];
            }
        }
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    NetRingPush(line);
}

static int WINAPI HookWsaSend(UINT_PTR s, WSABUFREC *bufs, DWORD count, DWORD *sent,
                              DWORD flags, void *ovl, void *comp)
{
    DWORD total = 0, i;
    int r = g_realWsaSend(s, bufs, count, sent, flags, ovl, comp);
    if ((r == 0 || r > 0) && sent) total = *sent;
    else if (bufs && !IsBadReadPtr(bufs, sizeof(WSABUFREC))) {
        for (i = 0; i < count; i++) total += bufs[i].len;
    }
    LogNetBufArray("WSASend", s, bufs, count, total);
    return r;
}

static int WINAPI HookWsaRecv(UINT_PTR s, WSABUFREC *bufs, DWORD count, DWORD *recvd,
                              DWORD *flags, void *ovl, void *comp)
{
    int r = g_realWsaRecv(s, bufs, count, recvd, flags, ovl, comp);
    if (r == 0 && recvd && *recvd) LogNetBufArray("WSARecv", s, bufs, count, *recvd);
    return r;
}

static void InstallNetLogShim(void);
static BOOL TraceEnabled(void);
static void InstallXignFileHooks(void);
static void InstallD3dxUnwrap(void);
static void InstallTraceHooks(void);
static void *MakeTrampolineVar(void *target);
static void PulseSocketEvent(UINT_PTR sock);
static void LogPtrModule(const char *tag, DWORD addr);


/* One dword of live data, so the client's own state can be read from the log
 * instead of guessed at. */
static void LogDword(const char *tag, DWORD addr)
{
    char line[160];
    char *p = line;

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, tag);
    p = Put(p, " @");
    p = PutHex(p, addr);
    p = Put(p, " = ");
    if (IsBadReadPtr((void *)(ULONG_PTR)addr, 4))
        p = Put(p, "unreadable");
    else
        p = PutHex(p, *(DWORD *)(ULONG_PTR)addr);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

/* Audition.exe is Themida packed: the real client code only exists after the
 * packer has decompressed it, so these addresses cannot be checked statically.
 * Dump both decision sites live, including the branch targets. */
static void DumpBoxSites(DWORD caller)
{
    if (caller >= 0x00CC2D60 && caller <= 0x00CC2DB5) {
        LogBytes("site1-code", 0x00CC2D60, 0x60);
        LogBytes("site1-taken", 0x00CC2D9B, 0x40);
        LogBytes("site1-head", 0x00CC2C60, 0x100);
        LogBytes("site1-caller", 0x00CC2C00, 0x200);
        InstallCrtExitHook();
        InstallPostQuitIat();
        Install5940Stub();
        InstallFakeXign();
        InstallConnectShim();
        InstallNetLogShim();
        InstallD3dxUnwrap();
        InstallTraceHooks();
        InstallTraceHooks();
        {
            DWORD slot = *(DWORD *)(ULONG_PTR)0x00D4B458;
            LogExportName("iat-d4b458", slot);
            LogExportName("iat-d4b410", *(DWORD *)(ULONG_PTR)0x00D4B410);
            LogDword("g044", 0x03C5E044);
            LogDword("g054", 0x03C5E054);
        }
        WriteGameDataDump();
        LogBytes("zcwave-cc2f90", 0x00CC2F80, 0x200);
        LogBytes("zcwave-wrapper", 0x00CC2F10, 0x140);
    }
    if (caller >= 0x00CC3790 && caller <= 0x00CC37E0) {
        LogBytes("site2-code", 0x00CC3790, 0x60);
        LogBytes("site2-taken", 0x00CC37BC, 0x40);
        LogBytes("site2-head", 0x00CC36A0, 0x100);
    }
}

/* The client's anti-cheat decisions live in unpacked code, so instead of
 * patching bytes we change where the message box returns to.  Both failure
 * branches are `test eax,eax / jne <success>` inside the same function, so
 * resuming at the jump target is exactly what a successful init looks like.
 * Our hook is stdcall and returns 1 (IDOK), so a `ret 16` leaves the stack the
 * same way a real MessageBoxA return does. */
static void RedirectBoxReturn(DWORD rsp, DWORD caller)
{
    DWORD *retslot;
    DWORD target = 0;
    char line[192];
    char *p = line;
    char flag[8];

    if (!GetEnvironmentVariableA("AYODANCE_REDIRECT", flag, sizeof(flag)))
        return;
    if (caller == 0x00CC2D8B) target = 0x00CC2D9B;
    else if (caller == 0x00CC37B4) target = 0x00CC37BC;
    if (!target) return;

    /* [esp] at entry is the return address slot.  Verify it. */
    retslot = (DWORD *)(ULONG_PTR)rsp;
    if (*(DWORD *)retslot != caller) {
        p = Put(p, "AYODANCE_SHIM  box retslot mismatch, skip: ");
        p = PutHex(p, *(DWORD *)retslot);
        p = Put(p, " != ");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
        return;
    }

    *retslot = target;

    p = Put(p, "AYODANCE_SHIM  box return redirected ");
    p = PutHex(p, caller);
    p = Put(p, " -> ");
    p = PutHex(p, target);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

/* ---------------------------------------------------------------- windows --
 * Wine runs on winewayland here, so no external tool can see the client's
 * windows.  Enumerate them from inside the process instead: this is what
 * answers "did the login screen actually come up". */
static HWND g_seen_wnd[64];
static int g_seen_vis[64];
static int g_seen_count;

typedef UINT (WINAPI *pfnGetWindowThreadProcessId)(HWND, LPDWORD);
typedef int  (WINAPI *pfnGetClassNameA)(HWND, LPSTR, int);
typedef int  (WINAPI *pfnGetWindowTextA)(HWND, LPSTR, int);
typedef BOOL (WINAPI *pfnIsWindowVisible)(HWND);
typedef BOOL (WINAPI *pfnEnumWindows)(WNDENUMPROC, LPARAM);

static BOOL WINAPI ProbeWindow(HWND hwnd, LPARAM lp)
{
    static pfnGetWindowThreadProcessId p_pid;
    static pfnGetClassNameA p_cls;
    static pfnGetWindowTextA p_title;
    static pfnIsWindowVisible p_vis;
    HMODULE u = GetModuleHandleA("user32.dll");
    DWORD pid = 0;
    int i;
    char cls[64];
    char title[128];
    char line[320];
    char *p = line;

    (void)lp;
    if (!p_pid) {
        p_pid = (pfnGetWindowThreadProcessId)(ULONG_PTR)GetProcAddress(u, "GetWindowThreadProcessId");
        p_cls = (pfnGetClassNameA)(ULONG_PTR)GetProcAddress(u, "GetClassNameA");
        p_title = (pfnGetWindowTextA)(ULONG_PTR)GetProcAddress(u, "GetWindowTextA");
        p_vis = (pfnIsWindowVisible)(ULONG_PTR)GetProcAddress(u, "IsWindowVisible");
        if (!p_pid || !p_cls || !p_title || !p_vis) return FALSE;
    }
    p_pid(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    for (i = 0; i < g_seen_count; i++)
        if (g_seen_wnd[i] == hwnd && g_seen_vis[i] == (int)p_vis(hwnd)) return TRUE;
    if (i < g_seen_count) {
        g_seen_vis[i] = (int)p_vis(hwnd);
    } else {
        if (g_seen_count >= 64) return TRUE;
        g_seen_wnd[g_seen_count] = hwnd;
        g_seen_vis[g_seen_count] = (int)p_vis(hwnd);
        g_seen_count++;
    }

    cls[0] = 0;
    title[0] = 0;
    p_cls(hwnd, cls, sizeof(cls));
    p_title(hwnd, title, sizeof(title));

    p = Put(p, "AYODANCE_SHIM  window ");
    p = PutHex(p, (DWORD)(ULONG_PTR)hwnd);
    p = Put(p, p_vis(hwnd) ? " visible class=" : " hidden class=");
    if (cls[0]) p = Put(p, cls);
    p = Put(p, " title=");
    if (title[0]) p = Put(p, title);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    return TRUE;
}

static DWORD WINAPI WindowWatch(LPVOID lp)
{
    pfnEnumWindows p_enum;
    (void)lp;

    p_enum = (pfnEnumWindows)(ULONG_PTR)GetProcAddress(GetModuleHandleA("user32.dll"), "EnumWindows");
    if (!p_enum) return 0;
    Sleep(400);
    for (;;) {
        static unsigned tick;
        p_enum(ProbeWindow, 0);
        if (++tick % 3 == 0) {
            char line[96];
            char *q = line;
            q = Put(q, "AYODANCE_SHIM  alive tick=");
            q = PutHex(q, tick);
            q = Put(q, " windows-seen=");
            q = PutHex(q, (DWORD)g_seen_count);
            *q++ = '\n';
            *q = 0;
            LogRaw(line);
        }
        Sleep(2000);
    }
    return 0;
}

static void StartWindowWatch(void)
{
    static BOOL started;
    if (!started) {
        started = TRUE;
        CreateThread(NULL, 0, WindowWatch, NULL, 0, NULL);
    }
}



/* Name the module a raw pointer belongs to, so IAT slots can be identified
 * without guessing (Themida redirects them to stubs in .boot). */
static void LogPtrModule(const char *tag, DWORD addr)
{
    HMODULE mod = NULL;
    char path[MAX_PATH];
    char line[400];
    char *p = line;
    DWORD n, i;

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, tag);
    p = Put(p, " = ");
    p = PutHex(p, addr);
    p = Put(p, " module=");
    if (!addr || !GetModuleHandleExA(4 /* FROM_ADDRESS */, (LPCSTR)(ULONG_PTR)addr, &mod)) {
        p = Put(p, "none");
    } else if (!GetModuleFileNameA(mod, path, sizeof(path))) {
        p = Put(p, "unnamed");
    } else {
        for (i = 0; path[i] && p < line + sizeof(line) - 4; i++)
            *p++ = path[i];
        (void)n;
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

/* Site 2's failure path is `push 0; call [0xD4B410]`.  If that slot is
 * PostQuitMessage, the client is told to quit before its window even exists,
 * and the CRT exit we chase is just the message loop draining.  IAT-hook it:
 * we can only do that from inside, and we forward unless asked not to. */
static void (WINAPI *g_pq_orig)(int);

static void WINAPI HookPostQuit(int code)
{
    char line[160];
    char *p = line;
    char flag[8];
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  PostQuit-or-whatever(");
    p = PutHex(p, (DWORD)code);
    p = Put(p, ") caller=");
    p = PutHex(p, caller);
    if (GetEnvironmentVariableA("AYODANCE_NOQUIT", flag, sizeof(flag))) {
        p = Put(p, " SWALLOWED\n");
        *p = 0;
        LogRaw(line);
        return;
    }
    p = Put(p, " forwarding\n");
    *p = 0;
    LogRaw(line);
    if (g_pq_orig) g_pq_orig(code);
}

static void InstallPostQuitIat(void)
{
    static BOOL done;
    DWORD slot = 0x00D4B410;
    DWORD *cell = (DWORD *)(ULONG_PTR)slot;
    DWORD old;
    HMODULE mod = NULL;
    char path[MAX_PATH];
    char line[192];
    char *p = line;
    unsigned i;
    int is_user32 = 0;

    if (done) return;
    done = TRUE;
    if (IsBadReadPtr(cell, 4)) return;

    old = *cell;
    LogPtrModule("iat-d4b410", old);
    if (!old || !GetModuleHandleExA(4, (LPCSTR)(ULONG_PTR)old, &mod)) return;
    if (!GetModuleFileNameA(mod, path, sizeof(path))) return;
    for (i = 0; path[i]; i++)
        if (path[i] == 'u' && path[i+1] == 's' && path[i+2] == 'e' && path[i+3] == 'r')
            is_user32 = 1;
    if (!is_user32) {
        LogRaw("AYODANCE_SHIM  iat-d4b410 is not user32, left alone\n");
        return;
    }

    g_pq_orig = (void (WINAPI *)(int))(ULONG_PTR)old;
    VirtualProtect(cell, 4, PAGE_READWRITE, &old);
    *cell = (DWORD)(ULONG_PTR)HookPostQuit;
    VirtualProtect(cell, 4, PAGE_READONLY, &old);

    p = Put(p, "AYODANCE_SHIM  iat-d4b410 hooked, orig=");
    p = PutHex(p, (DWORD)(ULONG_PTR)g_pq_orig);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

/* ------------------------------------------------------------ CRT exit ----
 * The process ends through the statically linked CRT (CDF61D -> IAT
 * ExitProcess), not at site 2.  CDF61D's prologue is the classic 5-byte
 * hotpatch sequence, so we can overwrite it with a jmp and execute the stolen
 * bytes in the thunk before jumping back.  That gives the exact caller.
 */
extern "C" { DWORD g_exit_rsp = 0; DWORD g_exit_back = 0; DWORD g_exit_ebp = 0; }
extern "C" void ExitLogC(void);
extern "C" void CrtExitThunk(void);

__asm__(
    ".text\n"
    ".globl _CrtExitThunk\n"
    "_CrtExitThunk:\n"
    "    movl %esp, _g_exit_rsp\n"
    "    movl %ebp, _g_exit_ebp\n"
    "    call _ExitLogC\n"
    "    movl %edi, %edi\n"
    "    pushl %ebp\n"
    "    movl %esp, %ebp\n"
    "    movl _g_exit_back, %eax\n"
    "    jmp *%eax\n"
);

extern "C" void ExitLogC(void)
{
    DWORD sp = g_exit_rsp;
    char line[256];
    char *p = line;

    p = Put(p, "AYODANCE_SHIM  crt-exit code=");
    p = PutHex(p, *(DWORD *)(ULONG_PTR)(sp + 4));
    p = Put(p, " flag=");
    p = PutHex(p, *(DWORD *)(ULONG_PTR)(sp + 8));
    p = Put(p, " caller=");
    p = PutHex(p, *(DWORD *)(ULONG_PTR)sp);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    LogAuditionStack("crt-exit-stack");
    {
        /* Walk the caller's ebp chain: [ebp+4] of the wrapper frame is the
         * game code that asked the CRT to exit. */
        DWORD ebp = g_exit_ebp;
        DWORD prev = 0;
        unsigned i;

        for (i = 0; ebp && i < 12; i++) {
            DWORD ret, next;
            char cl[192];
            char *q = cl;

            if (IsBadReadPtr((void *)(ULONG_PTR)ebp, 8)) break;
            ret = *(DWORD *)(ULONG_PTR)(ebp + 4);
            next = *(DWORD *)(ULONG_PTR)ebp;
            q = Put(q, "AYODANCE_SHIM  crt-exit-chain[");
            q = PutHex(q, i);
            q = Put(q, "] ebp=");
            q = PutHex(q, ebp);
            q = Put(q, " ret=");
            q = PutHex(q, ret);
            *q++ = '\n';
            *q = 0;
            LogRaw(cl);
            if (i < 2 && ret > 0x40) {
                char tag[32];
                char *t = tag;
                t = Put(t, "crt-caller");
                q = t;
                q = PutHex(q, i);
                *q++ = 0;
                LogBytes(tag, ret - 0x30, 0x90);
            }
            if (next <= ebp || next == prev) break;
            prev = ebp;
            ebp = next;
        }
    }
    LogDword("g64-at-crt-exit", 0x03C4EC64);
    LogBytes("crt-wrapper-head", 0x00CDF480, 0x200);
    LogBytes("exit-cand1", 0x00CEA900, 0x200);
    LogBytes("exit-cand2", 0x00CEFD80, 0x200);
}

static void InstallCrtExitHook(void)
{
    static BOOL done;
    HMODULE exe;
    DWORD target;
    unsigned char *code;
    DWORD old, rel;
    char line[192];
    char *p = line;

    if (done) return;
    done = TRUE;

    exe = GetModuleHandleA(NULL);
    if (!exe) exe = GetModuleHandleA("Audition.exe");
    if (!exe) {
        LogRaw("AYODANCE_SHIM  exe handle missing, crt-exit hook skipped\n");
        return;
    }
    target = (DWORD)(ULONG_PTR)exe + (0x00CDF61D - 0x00400000);
    code = (unsigned char *)(ULONG_PTR)target;

    p = Put(p, "AYODANCE_SHIM  crt-exit site target=");
    p = PutHex(p, target);
    p = Put(p, " bytes=");
    if (!IsBadReadPtr(code, 5)) {
        static const char d[] = "0123456789ABCDEF";
        int i;
        for (i = 0; i < 5; i++) {
            *p++ = d[(code[i] >> 4) & 0xF];
            *p++ = d[code[i] & 0xF];
        }
    } else p = Put(p, "unreadable");
    *p++ = '\n';
    *p = 0;
    LogRaw(line);

    if (IsBadReadPtr(code, 5)) return;
    if (code[0] != 0x8B || code[1] != 0xFF || code[2] != 0x55 ||
        code[3] != 0x8B || code[4] != 0xEC) {
        LogRaw("AYODANCE_SHIM  crt-exit prologue mismatch, hook skipped\n");
        return;
    }

    g_exit_back = target + 5;
    VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
    rel = (DWORD)(ULONG_PTR)CrtExitThunk - target - 5;
    code[0] = 0xE9;
    code[1] = (unsigned char)rel;
    code[2] = (unsigned char)(rel >> 8);
    code[3] = (unsigned char)(rel >> 16);
    code[4] = (unsigned char)(rel >> 24);
    VirtualProtect(code, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 16);
    LogRaw("AYODANCE_SHIM  crt-exit hook installed\n");
}


/* ------------------------------------------------------------ quit path ---
 * Main returns 0 about 0.7 s after its window appears, even with the site-2
 * PostQuitMessage swallowed.  Catch every PostQuitMessage/DestroyWindow in
 * the process (export patches, so Themida-resolved imports are covered too)
 * and dump the message-loop exports' prologues so trampolines can be built
 * for GetMessage/PeekMessage next round.  Both are swallowed: diagnostic.
 */
typedef void (WINAPI *pfnPostQuit)(int);
static pfnPostQuit g_realPostQuit;

static void WINAPI HookPostQuitExport(int code)
{
    char line[160];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  PostQuitMessage(");
    p = PutHex(p, (DWORD)code);
    p = Put(p, ") caller=");
    p = PutHex(p, caller);
    p = Put(p, " FORWARDED\n");
    *p = 0;
    LogRaw(line);
    FlushLog();
    /* Forward via the saved trampoline: swallowing WM_QUIT left
     * manual Alt+F4 quit spinning windowless (smoke-n2000). */
    if (g_realPostQuit) g_realPostQuit(code);
}

typedef BOOL (WINAPI *pfnDestroyWindow)(HWND);
static pfnDestroyWindow g_realDestroyWindow;
static DWORD g_destroy_guard_tid, g_destroy_guard_hwnd;
static unsigned g_destroy_guard_depth;

static BOOL WINAPI HookDestroyWindow(HWND hwnd)
{
    char line[192];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    HMODULE mod = NULL;
    BOOL from_wined3d = GetModuleHandleExA(4, (LPCSTR)(ULONG_PTR)caller, &mod) &&
                        mod == GetModuleHandleA("wined3d.dll");

    p = Put(p, "AYODANCE_SHIM  DestroyWindow(");
    p = PutHex(p, (DWORD)(ULONG_PTR)hwnd);
    p = Put(p, ") caller=");
    p = PutHex(p, caller);
    p = Put(p, " tid=");
    p = PutHex(p, GetCurrentThreadId());
    if (!from_wined3d && g_realDestroyWindow) {
        /* Game's own window: destroy for real so the login->lobby device
         * recreation sees a fresh window and CreateDevice succeeds.  Only
         * wined3d's swapchain fake-window destroys stay swallowed (those
         * triggered the dead-command-stream teardown class). */
        BOOL r;
        DWORD tid = GetCurrentThreadId();
        DWORD hv = (DWORD)(ULONG_PTR)hwnd;
        DWORD prev_tid, prev_hwnd;
        unsigned prev_depth;

        /* Re-entrancy guard: a real destroy can re-enter this hook
         * for the same hwnd (e.g. from a WM_DESTROY wndproc).
         * Swallow the nested call instead of recursing. */
        if (g_destroy_guard_depth && g_destroy_guard_tid == tid &&
            g_destroy_guard_hwnd == hv) {
            p = Put(p, " NESTED-SWALLOWED\n");
            *p = 0;
            LogRaw(line);
            return TRUE;
        }
        prev_tid = g_destroy_guard_tid;
        prev_hwnd = g_destroy_guard_hwnd;
        prev_depth = g_destroy_guard_depth;
        g_destroy_guard_tid = tid;
        g_destroy_guard_hwnd = hv;
        g_destroy_guard_depth++;
        p = Put(p, " FORWARDED\n");
        *p = 0;
        LogRaw(line);
        LogBytes("destroy-caller", caller - 0x40, 0xC0);
        r = g_realDestroyWindow(hwnd);
        g_destroy_guard_tid = prev_tid;
        g_destroy_guard_hwnd = prev_hwnd;
        g_destroy_guard_depth = prev_depth;
        {
            char line2[128];
            char *q = line2;
            q = Put(q, "AYODANCE_SHIM  DestroyWindow forwarded returned ");
            q = PutHex(q, (DWORD)r);
            *q++ = '\n';
            *q = 0;
            LogRaw(line2);
        }
        return r;
    }
    if (!from_wined3d) {
        p = Put(p, " SWALLOWED-NO-REAL\n");
        *p = 0;
        LogRaw(line);
        return TRUE;
    }
    p = Put(p, " SWALLOWED (wined3d fake window)\n");
    *p = 0;
    LogRaw(line);
    return TRUE;
}

/* All four message exports start with the 5-byte hotpatch sequence
 * (mov edi,edi; push ebp; mov ebp,esp), verified from live dumps, so a
 * trampoline can replay those bytes and jump back. */
static void *MakeTrampoline(void *target)
{
    unsigned char *code = (unsigned char *)target;
    unsigned char *tr;
    DWORD old, rel;
    int i;

    if (!target || IsBadReadPtr(code, 5)) return NULL;
    if (code[0] != 0x8B || code[1] != 0xFF || code[2] != 0x55 ||
        code[3] != 0x8B || code[4] != 0xEC)
        return NULL;
    tr = (unsigned char *)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_EXECUTE_READWRITE);
    if (!tr) return NULL;
    for (i = 0; i < 5; i++) tr[i] = code[i];
    rel = (DWORD)(ULONG_PTR)target + 5 - (DWORD)(ULONG_PTR)tr - 10;
    tr[5] = 0xE9;
    tr[6] = (unsigned char)rel;
    tr[7] = (unsigned char)(rel >> 8);
    tr[8] = (unsigned char)(rel >> 16);
    tr[9] = (unsigned char)(rel >> 24);
    VirtualProtect(tr, 16, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), tr, 16);
    return tr;
}

typedef int (WINAPI *pfnGetMessage)(LPMSG, HWND, UINT, UINT);
typedef BOOL (WINAPI *pfnPeekMessage)(LPMSG, HWND, UINT, UINT, UINT);

static pfnGetMessage g_realGMA, g_realGMW;
static pfnPeekMessage g_realPMA, g_realPMW;

static void LogMsgEvent(const char *what, DWORD id, DWORD hwnd, DWORD wparam)
{
    char line[192];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, what);
    p = Put(p, " msg=");
    p = PutHex(p, id);
    p = Put(p, " hwnd=");
    p = PutHex(p, hwnd);
    p = Put(p, " wParam=");
    p = PutHex(p, wparam);
    p = Put(p, " caller=");
    p = PutHex(p, caller);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

static BOOL InClientImage(DWORD addr);
static BOOL WaitLogWorthy(DWORD caller);

/* Novelty gate for message-wait ENTER/EXIT logging: returns the
 * per-caller log count when this call should be logged (first 3
 * per caller, then re-armed every 30s), 0 when suppressed. The
 * normal pump caller burns its budget early; a park in a
 * different code path shows up as a fresh caller. */
static DWORD g_msgwait_table[32][3];
static unsigned g_msgwait_next;

static unsigned MsgWaitGate(DWORD caller)
{
    DWORD now;
    unsigned i;

    if (!InClientImage(caller) && !WaitLogWorthy(caller)) return 0;
    now = LogNowMs();
    for (i = 0; i < 32; i++) {
        if (g_msgwait_table[i][0] == caller) {
            if (g_msgwait_table[i][1] < 3 ||
                now - g_msgwait_table[i][2] > 30000) {
                g_msgwait_table[i][1]++;
                g_msgwait_table[i][2] = now;
                return g_msgwait_table[i][1];
            }
            return 0;
        }
    }
    i = g_msgwait_next++ % 32;
    g_msgwait_table[i][0] = caller;
    g_msgwait_table[i][1] = 1;
    g_msgwait_table[i][2] = now;
    return 1;
}

static void LogWaitEnter(const char *what, DWORD caller, const char *extra,
                         unsigned count)
{
    char line[256];
    char *p = line;

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, what);
    p = Put(p, " ENTER caller=");
    p = PutHex(p, caller);
    p = Put(p, " tid=");
    p = PutHex(p, GetCurrentThreadId());
    p = Put(p, " ");
    p = Put(p, extra);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    if (count == 1)
        LogBytes("wait-caller", caller - 0x40, 0xC0);
}

static int WINAPI HookGetMessageA(LPMSG m, HWND h, UINT f1, UINT f2)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    unsigned logged = MsgWaitGate(caller);
    int r;

    if (logged) LogWaitEnter("GetMessageA", caller, "", logged);
    r = g_realGMA(m, h, f1, f2);
    if (logged) {
        char line[160];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  GetMessageA EXIT r=");
        p = PutHex(p, (DWORD)r);
        if (r > 0 && m && !IsBadReadPtr(m, 8)) {
            p = Put(p, " msg=");
            p = PutHex(p, (DWORD)m->message);
        }
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    if (r <= 0) LogMsgEvent("GetMessageA-quit", 0x12, 0, (DWORD)r);
    return r;
}

static int WINAPI HookGetMessageW(LPMSG m, HWND h, UINT f1, UINT f2)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    unsigned logged = MsgWaitGate(caller);
    int r;

    if (logged) LogWaitEnter("GetMessageW", caller, "", logged);
    r = g_realGMW(m, h, f1, f2);
    if (logged) {
        char line[160];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  GetMessageW EXIT r=");
        p = PutHex(p, (DWORD)r);
        if (r > 0 && m && !IsBadReadPtr(m, 8)) {
            p = Put(p, " msg=");
            p = PutHex(p, (DWORD)m->message);
        }
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    if (r <= 0) LogMsgEvent("GetMessageW-quit", 0x12, 0, (DWORD)r);
    if (r > 0 && m && !IsBadReadPtr(m, 8) && g_di_game_hwnd &&
        (DWORD)(ULONG_PTR)m->hwnd == g_di_game_hwnd &&
        (m->message == 0x1C || m->message == 0x06 || m->message == 0x07)) {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI activation msg=");
        p = PutHex(p, (DWORD)m->message);
        p = Put(p, " wparam=");
        p = PutHex(p, (DWORD)(ULONG_PTR)m->wParam);
        p = Put(p, " lparam=");
        p = PutHex(p, (DWORD)(ULONG_PTR)m->lParam);
        p = Put(p, " tid=");
        p = PutHex(p, GetCurrentThreadId());
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    DiMainthreadFocusCheck();
    return r;
}

static BOOL WINAPI HookPeekMessageA(LPMSG m, HWND h, UINT f1, UINT f2, UINT flags)
{
    BOOL r = g_realPMA(m, h, f1, f2, flags);
    if (r && m && (m->message == 0x12 || m->message == 0x10 || m->message == 0x2))
        LogMsgEvent("PeekMessageA", m->message, (DWORD)(ULONG_PTR)m->hwnd, (DWORD)m->wParam);
    return r;
}

static BOOL WINAPI HookPeekMessageW(LPMSG m, HWND h, UINT f1, UINT f2, UINT flags)
{
    BOOL r = g_realPMW(m, h, f1, f2, flags);
    if (r && m && (m->message == 0x12 || m->message == 0x10 || m->message == 0x2))
        LogMsgEvent("PeekMessageW", m->message, (DWORD)(ULONG_PTR)m->hwnd, (DWORD)m->wParam);
    else if (r && m && g_di_game_hwnd &&
             (DWORD)(ULONG_PTR)m->hwnd == g_di_game_hwnd &&
             (m->message == 0x1C || m->message == 0x06 || m->message == 0x07)) {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI activation(peek) msg=");
        p = PutHex(p, (DWORD)m->message);
        p = Put(p, " wparam=");
        p = PutHex(p, (DWORD)(ULONG_PTR)m->wParam);
        p = Put(p, " lparam=");
        p = PutHex(p, (DWORD)(ULONG_PTR)m->lParam);
        p = Put(p, " tid=");
        p = PutHex(p, GetCurrentThreadId());
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    DiMainthreadFocusCheck();
    return r;
}

static void InstallMsgHooks(HMODULE u)
{
    void *t;

    t = (void *)GetProcAddress(u, "GetMessageA");
    g_realGMA = (pfnGetMessage)MakeTrampolineVar(t);
    if (g_realGMA) PatchExport(u, "GetMessageA", (void *)HookGetMessageA);
    t = (void *)GetProcAddress(u, "GetMessageW");
    g_realGMW = (pfnGetMessage)MakeTrampolineVar(t);
    if (g_realGMW) PatchExport(u, "GetMessageW", (void *)HookGetMessageW);
    t = (void *)GetProcAddress(u, "PeekMessageA");
    g_realPMA = (pfnPeekMessage)MakeTrampolineVar(t);
    if (g_realPMA) PatchExport(u, "PeekMessageA", (void *)HookPeekMessageA);
    t = (void *)GetProcAddress(u, "PeekMessageW");
    g_realPMW = (pfnPeekMessage)MakeTrampolineVar(t);
    if (g_realPMW) PatchExport(u, "PeekMessageW", (void *)HookPeekMessageW);
}


/* Snapshot the client's unpacked data section so strings that only exist
 * after Themida decompression (dialog text included) can be grepped offline. */
static void WriteRangeDump(const char *path, DWORD lo, DWORD hi)
{
    HANDLE f;
    DWORD written;
    unsigned char *p;
    unsigned char *zero;
    const DWORD chunk = 0x10000;

    f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (!f || f == INVALID_HANDLE_VALUE) {
        LogRaw("AYODANCE_SHIM  range dump open failed\n");
        return;
    }
    zero = (unsigned char *)VirtualAlloc(NULL, chunk, MEM_COMMIT | MEM_RESERVE,
                                         PAGE_READWRITE);
    for (p = (unsigned char *)(ULONG_PTR)lo; (DWORD)(ULONG_PTR)p < hi; p += chunk) {
        if (IsBadReadPtr(p, chunk))
            WriteFile(f, zero, chunk, &written, NULL);
        else
            WriteFile(f, p, chunk, &written, NULL);
    }
    CloseHandle(f);
    LogRaw("AYODANCE_SHIM  range dump written\n");
}

static void WriteGameDataDump(void)
{
    static BOOL done;
    if (done) return;
    done = TRUE;
    WriteRangeDump("Z:\\tmp\\opencode\\ayodance-shim\\gamedata.bin",
                   0x00D4B000, 0x011A7000);
    WriteRangeDump("Z:\\tmp\\opencode\\ayodance-shim\\gametext.bin",
                   0x00400000, 0x00D4B000);
}

static void InstallQuitHooks(void)
{
    HMODULE u = GetModuleHandleA("user32.dll");

    if (!u) return;
    {
        void *pq = (void *)GetProcAddress(u, "PostQuitMessage");
        void *pq_tr = MakeTrampolineVar(pq);
        if (pq_tr) {
            g_realPostQuit = (pfnPostQuit)pq_tr;
            PatchExport(u, "PostQuitMessage", (void *)HookPostQuitExport);
            LogRaw("AYODANCE_SHIM  postquit trampoline ok (forwarding)\n");
        } else {
            /* No trampoline: leave the export unpatched so quits work
             * natively. NEVER fall back to the raw target address. */
            LogRaw("AYODANCE_SHIM  postquit trampoline failed; export left unpatched\n");
        }
    }
    {
        void *dw = (void *)GetProcAddress(u, "DestroyWindow");
        g_realDestroyWindow = (pfnDestroyWindow)MakeTrampolineVar(dw);
        if (!g_realDestroyWindow) {
            /* No trampoline: leave g_realDestroyWindow NULL. NEVER
             * fall back to the raw target address -- PatchExport
             * inline-hooks those bytes with a jmp to our hook, so
             * calling the target directly recurses into
             * HookDestroyWindow forever. */
            (void)dw;
            LogRaw("AYODANCE_SHIM  destroy trampoline failed; NONE (non-wined3d destroys will swallow)\n");
        }
    }
    PatchExport(u, "DestroyWindow", (void *)HookDestroyWindow);
    InstallMsgHooks(u);
}


/* Reverse export lookup: name the function an IAT slot points at.  Lets us
 * identify imports we cannot read names for (Themida-packed import data). */
static void LogExportName(const char *tag, DWORD addr)
{
    HMODULE mod = NULL;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_EXPORT_DIRECTORY *exp;
    DWORD *names, *ords, *funcs, target_rva, i;
    char line[384];
    char *p = line;

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, tag);
    p = Put(p, " addr=");
    p = PutHex(p, addr);
    p = Put(p, " export=");
    if (!addr || !GetModuleHandleExA(4, (LPCSTR)(ULONG_PTR)addr, &mod) || !mod)
        { p = Put(p, "none"); goto done; }
    dos = (IMAGE_DOS_HEADER *)mod;
    if (IsBadReadPtr(dos, sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_magic != IMAGE_DOS_SIGNATURE)
        { p = Put(p, "bad-dos"); goto done; }
    nt = (IMAGE_NT_HEADERS *)(unsigned char *)mod + dos->e_lfanew;
    if (IsBadReadPtr(nt, sizeof(IMAGE_NT_HEADERS)) ||
        nt->Signature != IMAGE_NT_SIGNATURE)
        { p = Put(p, "bad-nt"); goto done; }
    if (!nt->OptionalHeader.DataDirectory[0].VirtualAddress)
        { p = Put(p, "no-exports"); goto done; }
    exp = (IMAGE_EXPORT_DIRECTORY *)(unsigned char *)mod +
          nt->OptionalHeader.DataDirectory[0].VirtualAddress;
    if (IsBadReadPtr(exp, sizeof(IMAGE_EXPORT_DIRECTORY)))
        { p = Put(p, "bad-exp"); goto done; }
    names = (DWORD *)(unsigned char *)mod + exp->AddressOfNames;
    ords  = (DWORD *)(unsigned char *)mod + exp->AddressOfNameOrdinals;
    funcs = (DWORD *)(unsigned char *)mod + exp->AddressOfFunctions;
    target_rva = addr - (DWORD)(ULONG_PTR)mod;
    for (i = 0; i < exp->NumberOfNames; i++) {
        if (IsBadReadPtr(&ords[i], 4) || IsBadReadPtr(&names[i], 4)) break;
        if (funcs[ords[i]] == target_rva) {
            const char *nm = (const char *)(unsigned char *)mod + names[i];
            if (!IsBadReadPtr(nm, 2))
                while (*nm && p < line + sizeof(line) - 4) *p++ = *nm++;
            goto done;
        }
    }
    p = Put(p, "<unnamed>");
done:
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

/* 0x9C5940 is the predicate behind the "Error terdeteksi" countdown dialog:
 * true iff import [0xD4B458]() succeeds and globals 3C5E044!=0, 3C5E054==0.
 * Stubbing it to return 0 tells us whether the dialog is purely this local
 * gate.  Env-gated, diagnostic. */
static void Install5940Stub(void)
{
    static BOOL done;
    HMODULE exe;
    DWORD target;
    unsigned char *code;
    DWORD old;
    char flag[8];
    char line[160];
    char *p = line;

    if (done) return;
    if (!GetEnvironmentVariableA("AYODANCE_STUB5940", flag, sizeof(flag)))
        return;

    exe = GetModuleHandleA(NULL);
    if (!exe) exe = GetModuleHandleA("Audition.exe");
    if (!exe) return;
    target = (DWORD)(ULONG_PTR)exe + (0x009C5940 - 0x00400000);
    code = (unsigned char *)(ULONG_PTR)target;
    if (IsBadReadPtr(code, 6)) return;

    p = Put(p, "AYODANCE_SHIM  5940 bytes=");
    {
        static const char d[] = "0123456789ABCDEF";
        int i;
        for (i = 0; i < 6; i++) {
            *p++ = d[(code[i] >> 4) & 0xF];
            *p++ = d[code[i] & 0xF];
        }
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);

    if (code[0] != 0xFF || code[1] != 0x15) {
        return; /* not unpacked yet; poll thread retries */
    }
    done = TRUE;
    VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
    code[0] = 0x33; code[1] = 0xC0; code[2] = 0xC3; /* xor eax,eax; ret */
    VirtualProtect(code, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 16);
    LogRaw("AYODANCE_SHIM  5940 stubbed to return 0\n");
}


/* ------------------------------------------------------- x3.xem tracing ---
 * Who loads x3.xem and how are its entry points resolved?  Log LoadLibrary
 * and GetProcAddress calls that originate in the client image.  Returned
 * values are forwarded through trampolines, so behaviour is unchanged. */
typedef HMODULE (WINAPI *pfnLoadLibraryA)(LPCSTR);
typedef HMODULE (WINAPI *pfnLoadLibraryW)(LPCWSTR);
typedef FARPROC (WINAPI *pfnGetProcAddress)(HMODULE, LPCSTR);

static pfnLoadLibraryA g_realLoadA;
static pfnLoadLibraryW g_realLoadW;
static pfnGetProcAddress g_realGPA;
static unsigned g_gpa_logged;

static BOOL InClientImage(DWORD addr)
{
    return addr >= 0x00400000 && addr < 0x04400000;
}

static HMODULE WINAPI HookLoadLibraryA(LPCSTR path)
{
    HMODULE r = g_realLoadA(path);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    if (path && InClientImage(caller) && !IsBadReadPtr(path, 1)) {
        char line[256];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  LoadLibraryA ");
        while (*path && p < line + 180) *p++ = *path++;
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)(ULONG_PTR)r);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static HMODULE WINAPI HookLoadLibraryW(LPCWSTR path)
{
    HMODULE r = g_realLoadW(path);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    if (path && InClientImage(caller) && !IsBadReadPtr(path, 2)) {
        char line[256];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  LoadLibraryW ");
        while (*path && p < line + 180) *p++ = (char)*path++;
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)(ULONG_PTR)r);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static FARPROC WINAPI HookGetProcAddress(HMODULE mod, LPCSTR name)
{
    FARPROC r = g_realGPA(mod, name);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    if (InClientImage(caller) && g_gpa_logged < 300) {
        char line[256];
        char *p = line;
        g_gpa_logged++;
        p = Put(p, "AYODANCE_SHIM  GetProcAddress mod=");
        p = PutHex(p, (DWORD)(ULONG_PTR)mod);
        p = Put(p, " name=");
        if (!name) p = Put(p, "null");
        else if ((DWORD)(ULONG_PTR)name < 0x10000) {
            p = Put(p, "ordinal_");
            p = PutHex(p, (DWORD)(ULONG_PTR)name);
        } else if (!IsBadReadPtr(name, 1)) {
            while (*name && p < line + 200) *p++ = *name++;
        } else p = Put(p, "badptr");
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)(ULONG_PTR)r);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static void InstallXignTraceHooks(void)
{
    HMODULE k = GetModuleHandleA("kernel32.dll");
    void *t;

    {
        char flag[8];
        if (!GetEnvironmentVariableA("AYODANCE_XTRACE", flag, sizeof(flag)))
            return;
    }
    if (!k) return;
    LogBytes("prologue-LoadLibraryA", (DWORD)(ULONG_PTR)GetProcAddress(k, "LoadLibraryA"), 16);
    LogBytes("prologue-GetProcAddress", (DWORD)(ULONG_PTR)GetProcAddress(k, "GetProcAddress"), 16);
    t = (void *)GetProcAddress(k, "LoadLibraryA");
    g_realLoadA = (pfnLoadLibraryA)MakeTrampolineVar(t);
    if (g_realLoadA) PatchExport(k, "LoadLibraryA", (void *)HookLoadLibraryA);
    t = (void *)GetProcAddress(k, "LoadLibraryW");
    g_realLoadW = (pfnLoadLibraryW)MakeTrampolineVar(t);
    if (g_realLoadW) PatchExport(k, "LoadLibraryW", (void *)HookLoadLibraryW);
    t = (void *)GetProcAddress(k, "GetProcAddress");
    g_realGPA = (pfnGetProcAddress)MakeTrampolineVar(t);
    if (g_realGPA) PatchExport(k, "GetProcAddress", (void *)HookGetProcAddress);
    LogRaw("AYODANCE_SHIM  xigncode trace hooks installed\n");
}


/* ---------------------------------------------------- synchronous connect --
 * The login socket (122.102.49.67:18900) is used with WSAEventSelect and the
 * client then polls WSAEnumNetworkEvents forever: zero sends, zero recvs,
 * even though plain TCP connects fine from the host shell.  Wine's async
 * connect completion never fires for this socket.  Force the connect to run
 * blocking (temporarily clear FIONBIO), then restore nonblocking mode.
 * Env-gated: AYODANCE_SYNCCONNECT=1. */
typedef int (WINAPI *pfnWsaConnect)(UINT_PTR, const void *, int);
typedef int (WINAPI *pfnIoctlSocket)(UINT_PTR, LONG, ULONG *);
typedef int (WINAPI *pfnWsaGetLastError)(void);
typedef void (WINAPI *pfnWsaSetLastError)(int);

static pfnWsaConnect g_realConnect;
static UINT_PTR g_sync_socks[16];
static unsigned g_sync_sock_count;
static unsigned g_fd_injected;
static pfnIoctlSocket g_ioctlSocket;
static pfnWsaGetLastError g_wsaGetLastError;
static pfnWsaSetLastError g_wsaSetLastError;

static void LogConnectDest(const char *what, const void *name, int len)
{
    char line[224];
    char *p = line;
    const unsigned char *b = (const unsigned char *)name;

    (void)len;
    p = Put(p, "AYODANCE_SHIM  connect ");
    p = Put(p, what);
    if (name && !IsBadReadPtr(name, 8) && b[0] == 2 && b[1] == 0) {
        unsigned port = (b[2] << 8) | b[3];
        p = Put(p, " -> ");
        p = PutHex(p, b[4]); *p++ = '.';
        p = PutHex(p, b[5]); *p++ = '.';
        p = PutHex(p, b[6]); *p++ = '.';
        p = PutHex(p, b[7]);
        p = Put(p, ":");
        p = PutHex(p, port);
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

struct ConnectJob {
    UINT_PTR sock;
    unsigned char addr[32];
    int len;
};

static DWORD WINAPI ConnectWorker(LPVOID lp)
{
    ConnectJob *job = (ConnectJob *)lp;
    ULONG nb = 0;
    int r, err = 0;
    char line[160];
    char *p = line;

    if (g_ioctlSocket) g_ioctlSocket(job->sock, (LONG)0x8004667E /* FIONBIO */, &nb);
    r = g_realConnect(job->sock, job->addr, job->len);
    if (r != 0 && g_wsaGetLastError) err = g_wsaGetLastError();
    nb = 1;
    if (g_ioctlSocket) g_ioctlSocket(job->sock, (LONG)0x8004667E, &nb);

    p = Put(p, "AYODANCE_SHIM  async connect done sock=");
    p = PutHex(p, (DWORD)job->sock);
    p = Put(p, " result=");
    p = PutHex(p, (DWORD)r);
    p = Put(p, " wsaerr=");
    p = PutHex(p, (DWORD)err);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);

    if (r == 0 && g_sync_sock_count < 16)
        g_sync_socks[g_sync_sock_count++] = job->sock;
    if (r == 0) PulseSocketEvent(job->sock);
    return 0;
}

static int WINAPI HookConnect(UINT_PTR s, const void *name, int len)
{
    ConnectJob *job;
    int i;

    LogConnectDest("begin", name, len);
    job = (ConnectJob *)VirtualAlloc(NULL, sizeof(*job),
                                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!job) {
        if (g_wsaSetLastError) g_wsaSetLastError(10035);
        return -1;
    }
    job->sock = s;
    job->len = len < 32 ? len : 32;
    for (i = 0; i < job->len && name; i++)
        job->addr[i] = ((const unsigned char *)name)[i];

    if (!CreateThread(NULL, 0, ConnectWorker, job, 0, NULL)) {
        if (g_wsaSetLastError) g_wsaSetLastError(10035);
        return -1;
    }
    /* Mimic a normal async connect: would-block now, FD_CONNECT (injected
     * into WSAEnumNetworkEvents once the worker finishes) afterwards. */
    if (g_wsaSetLastError) g_wsaSetLastError(10035 /* WSAEWOULDBLOCK */);
    return -1;
}


/* The client waits for FD_CONNECT via WSAEnumNetworkEvents after registering
 * WSAEventSelect.  With our synchronous connect the socket is already
 * connected before that registration, and Wine never retroactively signals
 * FD_CONNECT, so the client polls forever and never sends its hello.
 * Report FD_CONNECT for sockets we connected synchronously. */
typedef int (WINAPI *pfnWsaEnumNetworkEvents)(UINT_PTR, UINT_PTR, void *);
static pfnWsaEnumNetworkEvents g_realEnumNetEvents;

static unsigned g_enum_logged;

static int WINAPI HookWsaEnumNetworkEvents(UINT_PTR s, UINT_PTR hEvent, void *events)
{
    int r = g_realEnumNetEvents(s, hEvent, events);
    unsigned i;

    if (r == 0 && events && !IsBadReadPtr(events, 44)) {
        LONG *ev = (LONG *)events;
        if (g_enum_logged < 30) {
            char line[128];
            char *q = line;
            g_enum_logged++;
            q = Put(q, "AYODANCE_SHIM  EnumNetEvents sock=");
            q = PutHex(q, (DWORD)s);
            q = Put(q, " real=");
            q = PutHex(q, (DWORD)ev[0]);
            *q++ = '\n';
            *q = 0;
            LogRaw(line);
        }
        for (i = 0; i < g_sync_sock_count; i++) {
            if (g_sync_socks[i] == s) {
                ev[0] |= 0x10;              /* FD_CONNECT */
                ev[1 + 4] = 0;              /* iErrorCode[FD_CONNECT_BIT] */
                ev[0] |= 0x02;              /* FD_WRITE: ready to send */
                ev[1 + 1] = 0;              /* iErrorCode[FD_WRITE_BIT] */
                if (g_fd_injected++ < 10)
                    OutputDebugStringA("AYODANCE_SHIM  injected FD_CONNECT\n");
                break;
            }
        }
    }
    return r;
}


typedef int (WINAPI *pfnSelect)(int, void *, void *, void *, void *);
typedef DWORD (WINAPI *pfnWsaWait)(DWORD, const UINT_PTR *, BOOL, DWORD, BOOL);

static pfnSelect g_realSelect;
static pfnWsaWait g_realWsaWait;
static unsigned g_wait_logged;

static unsigned FdCount(void *fds)
{
    if (!fds || IsBadReadPtr(fds, 4)) return 0xFFFFFFFF;
    return *(unsigned *)fds;
}

static int WINAPI HookSelect(int nfds, void *readfds, void *writefds, void *exceptfds, void *timeout)
{
    int r = g_realSelect(nfds, readfds, writefds, exceptfds, timeout);
    if (g_wait_logged < 30) {
        char line[224];
        char *p = line;
        g_wait_logged++;
        p = Put(p, "AYODANCE_SHIM  select nfds=");
        p = PutHex(p, (DWORD)nfds);
        p = Put(p, " r=");
        p = PutHex(p, FdCount(readfds));
        p = Put(p, " w=");
        p = PutHex(p, FdCount(writefds));
        p = Put(p, " x=");
        p = PutHex(p, FdCount(exceptfds));
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static DWORD WINAPI HookWsaWait(DWORD cEvents, const UINT_PTR *events, BOOL waitAll,
                                DWORD timeout, BOOL overlapped)
{
    DWORD use_timeout = timeout;
    if (use_timeout == 0xFFFFFFFF) use_timeout = 100; /* nudge: wake periodically */
    if (g_wait_logged < 40) {
        char line[192];
        char *p = line;
        g_wait_logged++;
        p = Put(p, "AYODANCE_SHIM  WsaWait events=");
        p = PutHex(p, cEvents);
        p = Put(p, " timeout=");
        p = PutHex(p, timeout);
        p = Put(p, " use=");
        p = PutHex(p, use_timeout);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return g_realWsaWait(cEvents, events, waitAll, use_timeout, overlapped);
}


/* Event-handle nudge: the client's net thread likely blocks in
 * WaitForSingleObject on the WSAEventSelect event handle.  Our synchronous
 * connect means Wine never signals that handle.  Track handles handed out by
 * WSACreateEvent and lie to waiters on them: report signaled immediately so
 * the client wakes, polls WSAEnumNetworkEvents (where we inject FD_CONNECT),
 * and proceeds to send its hello. */
typedef UINT_PTR (WINAPI *pfnWsaCreateEvent)(void);
typedef DWORD (WINAPI *pfnWaitForSingleObject)(HANDLE, DWORD);

static pfnWsaCreateEvent g_realCreateEvent;
static pfnWaitForSingleObject g_realWaitSingle;
static UINT_PTR g_wsa_events[64];
static unsigned g_wsa_event_count;
static unsigned g_wait_lies;

static UINT_PTR WINAPI HookWsaCreateEvent(void)
{
    UINT_PTR r = g_realCreateEvent();
    if (r && g_wsa_event_count < 64) {
        char line[128];
        char *p = line;
        g_wsa_events[g_wsa_event_count++] = r;
        p = Put(p, "AYODANCE_SHIM  WSACreateEvent -> ");
        p = PutHex(p, (DWORD)r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static DWORD WINAPI HookWaitForSingleObject(HANDLE h, DWORD timeout)
{
    unsigned i;
    (void)timeout;
    for (i = 0; i < g_wsa_event_count; i++) {
        if (g_wsa_events[i] == (UINT_PTR)h) {
            if (g_wait_lies++ < 20) {
                char line[128];
                char *p = line;
                p = Put(p, "AYODANCE_SHIM  wait lied (signaled) handle=");
                p = PutHex(p, (DWORD)(ULONG_PTR)h);
                *p++ = '\n';
                *p = 0;
                LogRaw(line);
            }
            return 0; /* WAIT_OBJECT_0 */
        }
    }
    return g_realWaitSingle(h, timeout);
}


/* Wake the client's net thread properly: remember which WSA event handle
 * belongs to each socket, and SetEvent it when our background connect
 * finishes (or immediately if EventSelect registers after completion).
 * Whatever the client waits on (single/multiple/msg waits), a signaled
 * event wakes it to poll WSAEnumNetworkEvents, where FD_CONNECT is set. */
typedef int (WINAPI *pfnWsaEventSelect)(UINT_PTR, UINT_PTR, LONG);
typedef BOOL (WINAPI *pfnSetEvent)(HANDLE);

static pfnWsaEventSelect g_realEventSelect;
static pfnSetEvent g_realSetEvent;
static UINT_PTR g_sock_events[16][2];
static unsigned g_sock_event_count;

static void PulseSocketEvent(UINT_PTR sock)
{
    unsigned i;
    for (i = 0; i < g_sock_event_count; i++) {
        if (g_sock_events[i][0] == sock) {
            if (g_realSetEvent) g_realSetEvent((HANDLE)g_sock_events[i][1]);
            OutputDebugStringA("AYODANCE_SHIM  pulsed socket event\n");
            return;
        }
    }
}

static int WINAPI HookWsaEventSelect(UINT_PTR s, UINT_PTR hEvent, LONG mask)
{
    int r = g_realEventSelect(s, hEvent, mask);
    char line[192];
    char *p = line;
    unsigned i;

    p = Put(p, "AYODANCE_SHIM  WSAEventSelect sock=");
    p = PutHex(p, (DWORD)s);
    p = Put(p, " ev=");
    p = PutHex(p, (DWORD)hEvent);
    p = Put(p, " mask=");
    p = PutHex(p, (DWORD)mask);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);

    if (hEvent && g_sock_event_count < 16) {
        g_sock_events[g_sock_event_count][0] = s;
        g_sock_events[g_sock_event_count][1] = hEvent;
        g_sock_event_count++;
    }
    for (i = 0; i < g_sync_sock_count; i++)
        if (g_sync_socks[i] == s) PulseSocketEvent(s);
    return r;
}

static void InstallConnectShim(void)
{
    static BOOL done;
    HMODULE w;
    void *t;
    char flag[8];

    if (done) return;
    done = TRUE;
    if (!GetEnvironmentVariableA("AYODANCE_SYNCCONNECT", flag, sizeof(flag)))
        return;

    w = GetModuleHandleA("WS2_32.dll");
    if (!w) w = LoadLibraryA("WS2_32.dll");
    if (!w) {
        LogRaw("AYODANCE_SHIM  ws2_32 unavailable for connect shim\n");
        return;
    }
    g_ioctlSocket = (pfnIoctlSocket)(ULONG_PTR)GetProcAddress(w, "ioctlsocket");
    g_wsaGetLastError = (pfnWsaGetLastError)(ULONG_PTR)GetProcAddress(w, "WSAGetLastError");
    g_wsaSetLastError = (pfnWsaSetLastError)(ULONG_PTR)GetProcAddress(w, "WSASetLastError");
    t = (void *)GetProcAddress(w, "connect");
    LogBytes("prologue-connect", (DWORD)(ULONG_PTR)t, 16);
    g_realConnect = (pfnWsaConnect)MakeTrampolineVar(t);
    t = (void *)GetProcAddress(w, "select");
    g_realSelect = (pfnSelect)MakeTrampolineVar(t);
    if (g_realSelect) PatchExport(w, "select", (void *)HookSelect);
    t = (void *)GetProcAddress(w, "WSAWaitForMultipleEvents");
    g_realWsaWait = (pfnWsaWait)MakeTrampolineVar(t);
    if (g_realWsaWait) PatchExport(w, "WSAWaitForMultipleEvents", (void *)HookWsaWait);
    {
        HMODULE k32b = GetModuleHandleA("kernel32.dll");
        if (k32b)
            g_realSetEvent = (pfnSetEvent)(ULONG_PTR)GetProcAddress(k32b, "SetEvent");
    }
    t = (void *)GetProcAddress(w, "WSAEventSelect");
    g_realEventSelect = (pfnWsaEventSelect)MakeTrampolineVar(t);
    if (g_realEventSelect)
        PatchExport(w, "WSAEventSelect", (void *)HookWsaEventSelect);
    t = (void *)GetProcAddress(w, "WSACreateEvent");
    g_realCreateEvent = (pfnWsaCreateEvent)MakeTrampolineVar(t);
    if (g_realCreateEvent)
        PatchExport(w, "WSACreateEvent", (void *)HookWsaCreateEvent);
    {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32) {
            t = (void *)GetProcAddress(k32, "WaitForSingleObject");
            LogBytes("prologue-WaitForSingleObject", (DWORD)(ULONG_PTR)t, 16);
            g_realWaitSingle = (pfnWaitForSingleObject)MakeTrampolineVar(t);
            if (g_realWaitSingle)
                PatchExport(k32, "WaitForSingleObject", (void *)HookWaitForSingleObject);
        }
    }
    t = (void *)GetProcAddress(w, "WSAEnumNetworkEvents");
    LogBytes("prologue-WSAEnumNetworkEvents", (DWORD)(ULONG_PTR)t, 16);
    g_realEnumNetEvents = (pfnWsaEnumNetworkEvents)MakeTrampolineVar(t);
    if (g_realEnumNetEvents)
        PatchExport(w, "WSAEnumNetworkEvents", (void *)HookWsaEnumNetworkEvents);
    if (g_realConnect) {
        PatchExport(w, "connect", (void *)HookConnect);
        LogRaw("AYODANCE_SHIM  synchronous-connect shim installed\n");
    } else {
        LogRaw("AYODANCE_SHIM  connect trampoline failed, shim skipped\n");
    }
}


/* Variable-length trampoline: replay whole prologue instructions (>=5 bytes)
 * then jump back.  ws2_32!connect starts 55 89E5 57 56 53 (push ebp;
 * mov ebp,esp; push edi; push esi; push ebx) -- 5 bytes exactly at the
 * push esi boundary -- which the fixed 5-byte hotpatch check rejected. */
static int InsnLen(const unsigned char *c)
{
    if (c[0] >= 0x50 && c[0] <= 0x5F) return 1;
    /* ModRM group: mov/store/load (89/8B/8D), xor (33), FF /r
     * (push/call/jmp/inc/dec mem). mod==0 rm==5 is disp32; rm==4
     * is SIB (disp32 iff SIB base==5: total 7 with opcode). */
    if (c[0] == 0x89 || c[0] == 0x8B || c[0] == 0x8D || c[0] == 0x33 || c[0] == 0xFF) {
        int mod = c[1] >> 6, rm = c[1] & 7;
        if (mod == 3) return 2;
        if (mod == 1) return rm == 4 ? 4 : 3;
        if (mod == 2) return rm == 4 ? 7 : 6;
        if (rm == 5) return 6;
        if (rm == 4) return (c[2] & 7) == 5 ? 7 : 3;
        return 2;
    }
    if (c[0] == 0x83 && (c[1] & 0xC0) == 0xC0) return 3;
    if (c[0] == 0x81 && (c[1] & 0xC0) == 0xC0) return 6;
    if (c[0] == 0xE8 || c[0] == 0x68) return 5;
    if (c[0] == 0x6A) return 2;                    /* push imm8 */
    if (c[0] == 0xA1 || c[0] == 0xA3) return 5;    /* mov moffs */
    if (c[0] == 0x64 || c[0] == 0x65) {            /* seg prefix, e.g. 64 A1 = mov eax,fs:[0] */
        int inner = InsnLen(c + 1);
        return inner ? inner + 1 : 0;
    }
    if (c[0] == 0x90) return 1;
    if (c[0] >= 0xB8 && c[0] <= 0xBF) return 5; /* mov reg,imm32 */
    if (c[0] == 0x60 || c[0] == 0x61) return 1;
    return 0;
}

static void *MakeTrampolineVar(void *target)
{
    unsigned char *code = (unsigned char *)target;
    unsigned char *tr;
    DWORD old, rel;
    int stolen = 0, i;

    if (!target || IsBadReadPtr(code, 8)) return NULL;
    /* Wine builtin spec stubs are a single indirect/relative jmp:
     * FF 25 <abs32> (jmp *IAT slot; the operand is absolute, so
     * the bytes copy verbatim to any address) or E9 <rel32>
     * (recompute the displacement for the trampoline address).
     * The generic length decoder below cannot handle either. */
    if (code[0] == 0xFF && code[1] == 0x25) {
        int k;
        tr = (unsigned char *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE,
                                           PAGE_EXECUTE_READWRITE);
        if (!tr) return NULL;
        for (k = 0; k < 6; k++) tr[k] = code[k];
        VirtualProtect(tr, 32, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), tr, 32);
        return tr;
    }
    if (code[0] == 0xE9) {
        DWORD dest = (DWORD)(ULONG_PTR)target + 5 +
                     (DWORD)*(int *)(code + 1);
        tr = (unsigned char *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE,
                                           PAGE_EXECUTE_READWRITE);
        if (!tr) return NULL;
        rel = dest - ((DWORD)(ULONG_PTR)tr + 5);
        tr[0] = 0xE9;
        tr[1] = (unsigned char)rel;
        tr[2] = (unsigned char)(rel >> 8);
        tr[3] = (unsigned char)(rel >> 16);
        tr[4] = (unsigned char)(rel >> 24);
        VirtualProtect(tr, 32, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), tr, 32);
        return tr;
    }
    while (stolen < 5) {
        int n = InsnLen(code + stolen);
        if (!n) return NULL;
        stolen += n;
    }
    if (stolen > 8) return NULL;
    tr = (unsigned char *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_EXECUTE_READWRITE);
    if (!tr) return NULL;
    for (i = 0; i < stolen; i++) tr[i] = code[i];
    rel = (DWORD)(ULONG_PTR)target + stolen - ((DWORD)(ULONG_PTR)tr + stolen + 5);
    tr[stolen] = 0xE9;
    tr[stolen+1] = (unsigned char)rel;
    tr[stolen+2] = (unsigned char)(rel >> 8);
    tr[stolen+3] = (unsigned char)(rel >> 16);
    tr[stolen+4] = (unsigned char)(rel >> 24);
    VirtualProtect(tr, 32, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), tr, 32);
    return tr;
}

typedef int (WINAPI *pfnSockSendRecv)(UINT_PTR, char *, int, int);
static pfnSockSendRecv g_realSend, g_realRecv;

static void LogNetBytes(const char *what, UINT_PTR s, const char *buf, int len)
{
    char line[240];
    char *p = line;
    int i, show;

    g_net_logged++;
    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, what);
    p = Put(p, " sock=");
    p = PutHex(p, (DWORD)s);
    p = Put(p, " len=");
    p = PutHex(p, (DWORD)len);
    p = Put(p, " data=");
    if (buf && len > 0 && !IsBadReadPtr(buf, 1)) {
        static const char hd[] = "0123456789ABCDEF";
        show = len < 48 ? len : 48;
        for (i = 0; i < show && p < line + sizeof(line) - 3; i++) {
            unsigned char c = (unsigned char)buf[i];
            *p++ = hd[(c >> 4) & 0xF];
            *p++ = hd[c & 0xF];
        }
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    NetRingPush(line);
}

static int WINAPI HookSend(UINT_PTR s, char *buf, int len, int flags)
{
    int r = g_realSend(s, buf, len, flags);
    if (r > 0) LogNetBytes("send", s, buf, r);
    return r;
}

static int WINAPI HookRecv(UINT_PTR s, char *buf, int len, int flags)
{
    int r = g_realRecv(s, buf, len, flags);
    if (r > 0) LogNetBytes("recv", s, buf, r);
    return r;
}


typedef int (WINAPI *pfnSendTo)(UINT_PTR, const char *, int, int, const void *, int);
typedef int (WINAPI *pfnRecvFrom)(UINT_PTR, char *, int, int, void *, int *);
typedef int (WINAPI *pfnWsaSendTo)(UINT_PTR, WSABUFREC *, DWORD, DWORD *, DWORD, const void *, int, void *, void *);
typedef int (WINAPI *pfnWsaRecvFrom)(UINT_PTR, WSABUFREC *, DWORD, DWORD *, DWORD *, void *, int *, void *, void *);

static pfnSendTo g_realSendTo;
static pfnRecvFrom g_realRecvFrom;
static pfnWsaSendTo g_realWsaSendTo;
static pfnWsaRecvFrom g_realWsaRecvFrom;

static int WINAPI HookSendTo(UINT_PTR s, const char *buf, int len, int flags, const void *to, int tolen)
{
    int r = g_realSendTo(s, buf, len, flags, to, tolen);
    (void)tolen;
    if (r > 0) LogNetBytes("sendto", s, buf, r);
    return r;
}

static int WINAPI HookRecvFrom(UINT_PTR s, char *buf, int len, int flags, void *from, int *fromlen)
{
    int r = g_realRecvFrom(s, buf, len, flags, from, fromlen);
    if (r > 0) LogNetBytes("recvfrom", s, buf, r);
    return r;
}

static int WINAPI HookWsaSendTo(UINT_PTR s, WSABUFREC *bufs, DWORD count, DWORD *sent,
                                DWORD flags, const void *to, int tolen, void *ovl, void *comp)
{
    DWORD total;
    int r;
    (void)tolen;
    r = g_realWsaSendTo(s, bufs, count, sent, flags, to, tolen, ovl, comp);
    total = (sent && (r == 0)) ? *sent : 0;
    LogNetBufArray("WSASendTo", s, bufs, count, total);
    return r;
}

static int WINAPI HookWsaRecvFrom(UINT_PTR s, WSABUFREC *bufs, DWORD count, DWORD *recvd,
                                  DWORD *flags, void *from, int *fromlen, void *ovl, void *comp)
{
    int r = g_realWsaRecvFrom(s, bufs, count, recvd, flags, from, fromlen, ovl, comp);
    if (r == 0 && recvd && *recvd) LogNetBufArray("WSARecvFrom", s, bufs, count, *recvd);
    return r;
}


/* ------------------------------------------------- x3.xem file/SCM tracing --
 * x3.xem is manually mapped: expect CreateFile on the .xem container, then
 * OpenSCManager/CreateService/StartService for xhunter1.sys (which cannot
 * load under Wine).  Log those calls; optionally fake SCM success so the
 * real .xem can initialize in user mode. */
typedef HANDLE (WINAPI *pfnCreateFileA)(LPCSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI *pfnCreateFileW)(LPCWSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *pfnDeviceIoControl)(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
typedef void *(WINAPI *pfnOpenSCManagerA)(LPCSTR, LPCSTR, DWORD);
typedef void *(WINAPI *pfnCreateServiceA)(void *, LPCSTR, LPCSTR, DWORD, DWORD, DWORD, DWORD, LPCSTR, LPCSTR, DWORD *, LPCSTR, LPCSTR, LPCSTR);
typedef BOOL (WINAPI *pfnStartServiceA)(void *, DWORD, LPCSTR *);
typedef void *(WINAPI *pfnOpenServiceA)(void *, LPCSTR, DWORD);

static pfnCreateFileA g_realCreateFileA;
static pfnCreateFileW g_realCreateFileW;
static pfnDeviceIoControl g_realDeviceIoControl;
static pfnOpenSCManagerA g_realOpenSCManagerA;
static pfnCreateServiceA g_realCreateServiceA;
static pfnStartServiceA g_realStartServiceA;
static pfnOpenServiceA g_realOpenServiceA;
static void *g_fake_sc_handle;
static unsigned g_file_logged;

static void *FakeScHandle(void)
{
    if (!g_fake_sc_handle)
        g_fake_sc_handle = VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    return g_fake_sc_handle;
}

static BOOL FakeScmEnabled(void)
{
    static int enabled = -1;
    char flag[8];
    if (enabled < 0)
        enabled = GetEnvironmentVariableA("AYODANCE_FAKE_SCM", flag, sizeof(flag)) ? 1 : 0;
    return enabled != 0;
}

static BOOL ContainsI(const char *s, const char *needle)
{
    unsigned i, j;
    if (!s || IsBadReadPtr(s, 1)) return FALSE;
    for (i = 0; s[i]; i++) {
        for (j = 0; needle[j]; j++) {
            char a = s[i + j], b = needle[j];
            if (!a) return FALSE;
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (!needle[j]) return TRUE;
    }
    return FALSE;
}

static void LogScmCall(const char *fn, const char *name, void *result, int faked)
{
    char line[256];
    char *p = line;
    p = Put(p, "AYODANCE_SHIM  SCM ");
    p = Put(p, fn);
    if (name && !IsBadReadPtr(name, 1)) {
        p = Put(p, " name=");
        while (*name && p < line + 170) *p++ = *name++;
    }
    p = Put(p, " -> ");
    p = PutHex(p, (DWORD)(ULONG_PTR)result);
    if (faked) p = Put(p, " FAKED");
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

static HANDLE WINAPI HookCreateFileA(LPCSTR path, DWORD access, DWORD share, void *sec,
                                     DWORD disp, DWORD attr, HANDLE templ)
{
    HANDLE r = g_realCreateFileA(path, access, share, sec, disp, attr, templ);
    if (path && g_file_logged < 100 &&
        (InClientImage((DWORD)(ULONG_PTR)__builtin_return_address(0)) ||
         ContainsI(path, ".xem") || ContainsI(path, "xhunter") ||
         ContainsI(path, "xigncode"))) {
        g_file_logged++;
        char line[320];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  CreateFileA ");
        while (*path && p < line + 220) *p++ = *path++;
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)(ULONG_PTR)r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static HANDLE WINAPI HookCreateFileW(LPCWSTR path, DWORD access, DWORD share, void *sec,
                                     DWORD disp, DWORD attr, HANDLE templ)
{
    HANDLE r = g_realCreateFileW(path, access, share, sec, disp, attr, templ);
    if (path && !IsBadReadPtr(path, 2)) {
        char narrow[260];
        unsigned i;
        for (i = 0; i < 259 && path[i]; i++) narrow[i] = (char)path[i];
        narrow[i] = 0;
        if (ContainsI(narrow, ".xem") || ContainsI(narrow, "xhunter") ||
            ContainsI(narrow, "xigncode")) {
            char line[320];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  CreateFileW ");
            { unsigned k2; for (k2 = 0; narrow[k2] && p < line + 220; k2++) *p++ = narrow[k2]; }
            p = Put(p, " -> ");
            p = PutHex(p, (DWORD)(ULONG_PTR)r);
            p = Put(p, " caller=");
            p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
    }
    return r;
}

static BOOL WINAPI HookDeviceIoControl(HANDLE h, DWORD code, void *inbuf, DWORD inlen,
                                       void *outbuf, DWORD outlen, DWORD *done, void *ovl)
{
    BOOL r = g_realDeviceIoControl(h, code, inbuf, inlen, outbuf, outlen, done, ovl);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    if (g_file_logged < 60) {
        char line[192];
        char *p = line;
        g_file_logged++;
        p = Put(p, "AYODANCE_SHIM  DeviceIoControl h=");
        p = PutHex(p, (DWORD)(ULONG_PTR)h);
        p = Put(p, " code=");
        p = PutHex(p, code);
        p = Put(p, " in=");
        p = PutHex(p, inlen);
        p = Put(p, " out=");
        p = PutHex(p, outlen);
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " err=");
        p = PutHex(p, (DWORD)GetLastError());
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static void *WINAPI HookOpenSCManagerA(LPCSTR machine, LPCSTR db, DWORD access)
{
    void *r;
    (void)machine; (void)db; (void)access;
    if (FakeScmEnabled()) {
        r = FakeScHandle();
        LogScmCall("OpenSCManagerA", NULL, r, 1);
        return r;
    }
    r = g_realOpenSCManagerA(machine, db, access);
    LogScmCall("OpenSCManagerA", NULL, r, 0);
    return r;
}

static void *WINAPI HookCreateServiceA(void *scm, LPCSTR name, LPCSTR display, DWORD access,
                                       DWORD type, DWORD start, DWORD errctl, LPCSTR binpath,
                                       LPCSTR group, DWORD *tag, LPCSTR deps, LPCSTR user, LPCSTR pass)
{
    void *r;
    (void)display; (void)access; (void)type; (void)start; (void)errctl;
    (void)group; (void)tag; (void)deps; (void)user; (void)pass;
    if (FakeScmEnabled()) {
        r = FakeScHandle();
        LogScmCall("CreateServiceA(binpath)", binpath, r, 1);
        LogScmCall("CreateServiceA(name)", name, r, 1);
        return r;
    }
    r = g_realCreateServiceA(scm, name, display, access, type, start, errctl,
                             binpath, group, tag, deps, user, pass);
    LogScmCall("CreateServiceA", name, r, 0);
    return r;
}

static BOOL WINAPI HookStartServiceA(void *svc, DWORD count, LPCSTR *args)
{
    BOOL r;
    (void)count; (void)args;
    if (FakeScmEnabled()) {
        LogScmCall("StartServiceA", NULL, (void *)(ULONG_PTR)1, 1);
        return TRUE;
    }
    r = g_realStartServiceA(svc, count, args);
    LogScmCall("StartServiceA", NULL, (void *)(ULONG_PTR)r, 0);
    return r;
}

static void *WINAPI HookOpenServiceA(void *scm, LPCSTR name, DWORD access)
{
    void *r;
    (void)access;
    if (FakeScmEnabled()) {
        r = FakeScHandle();
        LogScmCall("OpenServiceA", name, r, 1);
        return r;
    }
    r = g_realOpenServiceA(scm, name, access);
    LogScmCall("OpenServiceA", name, r, 0);
    return r;
}


typedef LPVOID (WINAPI *pfnVirtualAlloc)(LPVOID, SIZE_T, DWORD, DWORD);
static pfnVirtualAlloc g_realVirtualAlloc;
static unsigned g_valloc_logged;
static BOOL g_xem_dumped;



/* -------------------------------------------- xem entry/resolver tracing --
 * The loader copies an embedded PE from .rdata (VA 0xDE06C0) into a fresh
 * RWX allocation and calls entry+0x1CC0.  Patch the *source* copy before the
 * memcpy (from the VirtualAlloc hook) so the copy carries our detours:
 * entry wrap-call (logs args + result) and resolver pre-log (hash, module). */
extern "C" { DWORD g_xem_base = 0; DWORD g_xem_entry = 0; DWORD g_res_back = 0; }
extern "C" void ResPreLogC(unsigned hash, unsigned mod, unsigned sarg);

static int WINAPI StubAddFunctionTable(void *a, unsigned b, unsigned c)
{
    (void)a; (void)b; (void)c;
    OutputDebugStringA("AYODANCE_SHIM  stub RtlAddFunctionTable called\n");
    return 1;
}

static int WINAPI StubDeleteFunctionTable(void *a)
{
    (void)a;
    OutputDebugStringA("AYODANCE_SHIM  stub RtlDeleteFunctionTable called\n");
    return 1;
}

extern "C" unsigned ResPostLogC(unsigned hash, unsigned mod, unsigned result)
{
    static unsigned logged;
    char line[192];
    char *p = line;

    /* Wine i386 ntdll does not export the x64 unwind-registration APIs that
     * Microsoft's does; xem treats the failed resolve as fatal.  Hand back
     * stubs (stdcall shapes match the MS signatures). */
    if (hash == 0x4E62601Bu) {
        OutputDebugStringA("AYODANCE_SHIM  resolve override RtlAddFunctionTable\n");
        return (unsigned)(ULONG_PTR)StubAddFunctionTable;
    }
    if (hash == 0x27154A05u) {
        OutputDebugStringA("AYODANCE_SHIM  resolve override RtlDeleteFunctionTable\n");
        return (unsigned)(ULONG_PTR)StubDeleteFunctionTable;
    }
    if (logged++ >= 200) return 0xFFFFFFFFu;
    p = Put(p, "AYODANCE_SHIM  xem resolve mod=");
    p = PutHex(p, mod);
    p = Put(p, " hash=");
    p = PutHex(p, hash);
    p = Put(p, " -> ");
    p = PutHex(p, result);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    return 0xFFFFFFFFu;
}

extern "C" void EntryPreLogC(unsigned arg1, unsigned arg7);
extern "C" void EntryPostLogC(unsigned result);
extern "C" void ResThunk(void);
extern "C" void EntryThunk(void);

extern "C" { DWORD g_res_last_mod = 0; DWORD g_res_last_hash = 0; }
extern "C" { DWORD g_res_retaddr = 0; DWORD g_entry_retaddr = 0; }
extern "C" unsigned ResPostLogC(unsigned hash, unsigned mod, unsigned result);

__asm__(
    ".text\n"
    ".globl _ResThunk\n"
    "_ResThunk:\n"
    "    movl (%esp), %eax\n"
    "    movl %eax, _g_res_retaddr\n"
    "    pushl %edx\n"
    "    pushl %ecx\n"
    "    movl 12(%esp), %eax\n"
    "    pushl %eax\n"
    "    pushl %ecx\n"
    "    pushl %edx\n"
    "    call _ResPreLogC\n"
    "    addl $12, %esp\n"
    "    popl %ecx\n"
    "    popl %edx\n"
    "    pushl %ebp\n"
    "    movl %esp, %ebp\n"
    "    subl $0xBC, %esp\n"
    "    movl $_ResCont, 4(%ebp)\n"
    "    movl _g_res_back, %eax\n"
    "    jmp *%eax\n"
    ".globl _ResCont\n"
    "_ResCont:\n"
    "    pushl %eax\n"
    "    pushl %eax\n"
    "    movl _g_res_last_mod, %eax\n"
    "    pushl %eax\n"
    "    movl _g_res_last_hash, %eax\n"
    "    pushl %eax\n"
    "    call _ResPostLogC\n"
    "    addl $12, %esp\n"
    "    cmpl $-1, %eax\n"
    "    je 1f\n"
    "    popl %edx\n"
    "    movl _g_res_retaddr, %ecx\n"
    "    jmp *%ecx\n"
    "1:\n"
    "    popl %eax\n"
    "    movl _g_res_retaddr, %ecx\n"
    "    jmp *%ecx\n"
    ".globl _EntryThunk\n"
    "_EntryThunk:\n"
    "    movl (%esp), %eax\n"
    "    movl %eax, _g_entry_retaddr\n"
    "    movl 28(%esp), %eax\n"
    "    pushl %eax\n"
    "    movl 8(%esp), %eax\n"
    "    pushl %eax\n"
    "    call _EntryPreLogC\n"
    "    addl $8, %esp\n"
    "    pushl %ebp\n"
    "    movl %esp, %ebp\n"
    "    andl $-16, %esp\n"
    "    movl $_EntryCont, 4(%ebp)\n"
    "    movl _g_xem_entry, %eax\n"
    "    jmp *%eax\n"
    ".globl _EntryCont\n"
    "_EntryCont:\n"
    "    pushl %eax\n"
    "    pushl %eax\n"
    "    call _EntryPostLogC\n"
    "    addl $4, %esp\n"
    "    popl %eax\n"
    "    movl _g_entry_retaddr, %ecx\n"
    "    jmp *%ecx\n"
);

static unsigned g_res_logged;
static unsigned g_entry_logged;

extern "C" void ResPreLogC(unsigned hash, unsigned mod, unsigned sarg)
{
    g_res_last_mod = mod;
    g_res_last_hash = hash;
    if (g_res_logged++ >= 200) return;
    {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  xem resolve mod=");
        p = PutHex(p, mod);
        p = Put(p, " hash=");
        p = PutHex(p, hash);
        p = Put(p, " sarg=");
        p = PutHex(p, sarg);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
}

extern "C" void EntryPreLogC(unsigned arg1, unsigned arg7)
{
    char line[192];
    char *p = line;
    g_entry_logged++;
    p = Put(p, "AYODANCE_SHIM  xem entry arg1(globals)=");
    p = PutHex(p, arg1);
    p = Put(p, " arg7(module)=");
    p = PutHex(p, arg7);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    if (arg1) LogBytes("xem-globals-pre", arg1, 48);
}

extern "C" void EntryPostLogC(unsigned result)
{
    char line[128];
    char *p = line;
    p = Put(p, "AYODANCE_SHIM  xem entry result=");
    p = PutHex(p, result);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

static void PatchXemSource(DWORD alloc_base)
{
    HMODULE exe;
    {
        char flag[8];
        if (!GetEnvironmentVariableA("AYODANCE_XEM_PATCH", flag, sizeof(flag)))
            return;
    }
    DWORD src;
    unsigned char *code;
    DWORD old, rel;
    char line[192];
    char *p = line;

    exe = GetModuleHandleA(NULL);
    if (!exe) exe = GetModuleHandleA("Audition.exe");
    if (!exe) return;
    src = (DWORD)(ULONG_PTR)exe + (0x00DE06C0 - 0x00400000);
    g_xem_base = alloc_base;
    g_xem_entry = alloc_base + 0x1CC6; /* entry+6: after stolen prologue */
    g_res_back = alloc_base + 0x16F9;

    /* resolver at src+0x16F0: 55 8B EC 81 EC BC 00 00 00 (steal 9) */
    code = (unsigned char *)(ULONG_PTR)(src + 0x16F0);
    if (!IsBadReadPtr(code, 9) && code[0] == 0x55 && code[1] == 0x8B &&
        code[2] == 0xEC && code[3] == 0x81 && code[4] == 0xEC) {
        VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
        /* rel32 is position-dependent: compute it for the destination VA
         * (the allocation the memcpy copies to), not the source VA. */
        rel = (DWORD)(ULONG_PTR)ResThunk - (alloc_base + 0x16F0) - 5;
        code[0] = 0xE9;
        code[1] = (unsigned char)rel;
        code[2] = (unsigned char)(rel >> 8);
        code[3] = (unsigned char)(rel >> 16);
        code[4] = (unsigned char)(rel >> 24);
        code[5] = 0x90; code[6] = 0x90; code[7] = 0x90; code[8] = 0x90;
        VirtualProtect(code, 16, old, &old);
        FlushInstructionCache(GetCurrentProcess(), code, 16);
        LogRaw("AYODANCE_SHIM  xem resolver source patched\n");
    } else {
        p = Put(p, "AYODANCE_SHIM  xem resolver source bytes mismatch\n");
        *p = 0;
        LogRaw(line);
    }

    /* entry at src+0x1CC0: 55 8B EC 83 E4 F0 (steal 6, wrap-call: no replay) */
    code = (unsigned char *)(ULONG_PTR)(src + 0x1CC0);
    if (!IsBadReadPtr(code, 6) && code[0] == 0x55 && code[1] == 0x8B &&
        code[2] == 0xEC && code[3] == 0x83 && code[4] == 0xE4 && code[5] == 0xF0) {
        VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
        rel = (DWORD)(ULONG_PTR)EntryThunk - (alloc_base + 0x1CC0) - 5;
        code[0] = 0xE9;
        code[1] = (unsigned char)rel;
        code[2] = (unsigned char)(rel >> 8);
        code[3] = (unsigned char)(rel >> 16);
        code[4] = (unsigned char)(rel >> 24);
        code[5] = 0x90;
        VirtualProtect(code, 16, old, &old);
        FlushInstructionCache(GetCurrentProcess(), code, 16);
        LogRaw("AYODANCE_SHIM  xem entry source patched\n");
    } else {
        LogRaw("AYODANCE_SHIM  xem entry source bytes mismatch\n");
    }

    /* FD11200 is a bounded substring search (needle '?' = wildcard) used as
     * an integrity check; it returns 0 under Wine and the caller bails with
     * 0xE00107D1.  Make it always "find" the needle at the haystack start. */
    code = (unsigned char *)(ULONG_PTR)(src + 0x1200);
    if (!IsBadReadPtr(code, 9) && code[0] == 0x55 && code[1] == 0x8B &&
        code[2] == 0xEC && code[3] == 0x51 && code[4] == 0x56) {
        VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
        code[0] = 0x8B; code[1] = 0xC1;             /* mov eax, ecx */
        code[2] = 0xC2; code[3] = 0x08; code[4] = 0x00; /* ret 8 */
        code[5] = 0x90; code[6] = 0x90; code[7] = 0x90; code[8] = 0x90;
        VirtualProtect(code, 16, old, &old);
        FlushInstructionCache(GetCurrentProcess(), code, 16);
        LogRaw("AYODANCE_SHIM  xem searcher source patched (always found)\n");
    } else {
        LogRaw("AYODANCE_SHIM  xem searcher source bytes mismatch\n");
    }
}

static DWORD WINAPI DumpXemThread(LPVOID lp)
{
    unsigned char *base = (unsigned char *)lp;
    unsigned i;

    /* The loader memcpys the 128 KB payload in right after this allocation
     * and frees it again after the entry call, so poll briefly until the
     * copy lands, then snapshot the whole region. */
    for (i = 0; i < 4000; i++) {
        if (!IsBadReadPtr(base + 0x1000, 16) &&
            (*(DWORD *)(base + 0x1000) || *(DWORD *)(base + 0x8000) ||
             *(DWORD *)(base + 0x10000))) {
            HANDLE f = CreateFileA("Z:\\tmp\\opencode\\ayodance-shim\\xem.bin",
                                   GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (f && f != INVALID_HANDLE_VALUE) {
                DWORD written;
                WriteFile(f, base, 0x20000, &written, NULL);
                CloseHandle(f);
                g_xem_dumped = TRUE;
                LogRaw("AYODANCE_SHIM  xem.bin dumped (delayed, post-copy)\n");
            }
            return 0;
        }
        Sleep(0);
    }
    LogRaw("AYODANCE_SHIM  xem dump timed out (copy never seen)\n");
    return 0;
}

static LPVOID WINAPI HookVirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD prot)
{
    LPVOID r = g_realVirtualAlloc(addr, size, type, prot);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    if (r && InClientImage(caller)) {
        if (size >= 0x10000 && g_valloc_logged < 50) {
            char line[192];
            char *p = line;
            g_valloc_logged++;
            p = Put(p, "AYODANCE_SHIM  VirtualAlloc -> ");
            p = PutHex(p, (DWORD)(ULONG_PTR)r);
            p = Put(p, " size=");
            p = PutHex(p, (DWORD)size);
            p = Put(p, " prot=");
            p = PutHex(p, prot);
            p = Put(p, " caller=");
            p = PutHex(p, caller);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
        if (size == 0x20000 && (prot & 0x40) &&
            caller >= 0x00CC0000 && caller < 0x00CD0000) {
            PatchXemSource((DWORD)(ULONG_PTR)r);
            if (!g_xem_dumped) {
                g_xem_dumped = TRUE; /* claim before thread runs */
                CreateThread(NULL, 0, DumpXemThread, r, 0, NULL);
            }
        }
    }
    return r;
}


/* ntdll file/device calls: the mapped xem may bypass kernel32 entirely and
 * talk to xhunter1.sys via NtCreateFile/NtDeviceIoControlFile directly. */
typedef unsigned int NTSTATUS_T;
typedef NTSTATUS_T (NTAPI *pfnNtCreateFile)(void *, unsigned, void *, void *, long *, unsigned, unsigned, unsigned, unsigned, void *, unsigned);
typedef NTSTATUS_T (NTAPI *pfnNtOpenFile)(void *, unsigned, void *, void *, unsigned, unsigned);
typedef NTSTATUS_T (NTAPI *pfnNtDeviceIoControlFile)(void *, void *, void *, void *, void *, unsigned, void *, unsigned, void *, unsigned);

static pfnNtCreateFile g_realNtCreateFile;
static pfnNtOpenFile g_realNtOpenFile;
static pfnNtDeviceIoControlFile g_realNtDeviceIoControlFile;
static unsigned g_nt_logged;

static void LogNtObjectName(const char *what, void *oa, NTSTATUS_T status)
{
    char line[320];
    char *p = line;
    void *nameptr;
    unsigned short len;
    const unsigned short *buf;

    if (g_nt_logged >= 80) return;
    g_nt_logged++;
    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, what);
    p = Put(p, " status=");
    p = PutHex(p, status);
    nameptr = NULL;
    if (oa && !IsBadReadPtr((char *)oa + 8, 4))
        nameptr = *(void **)((char *)oa + 8);
    if (nameptr && !IsBadReadPtr(nameptr, 4)) {
        len = *(unsigned short *)nameptr;
        buf = *(const unsigned short **)((char *)nameptr + 4);
        if (buf && !IsBadReadPtr(buf, 2)) {
            unsigned i;
            p = Put(p, " name=");
            for (i = 0; i < (len / 2) && p < line + 250; i++) {
                unsigned short ch = buf[i];
                *p++ = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '.';
            }
        }
    }
    p = Put(p, " caller=");
    p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

static NTSTATUS_T NTAPI HookNtCreateFile(void *handle, unsigned access, void *oa, void *iosb,
                                         long *allocsize, unsigned attrs, unsigned share,
                                         unsigned disp, unsigned options, void *ea, unsigned ealen)
{
    NTSTATUS_T r = g_realNtCreateFile(handle, access, oa, iosb, allocsize, attrs, share,
                                      disp, options, ea, ealen);
    LogNtObjectName("NtCreateFile", oa, r);
    return r;
}

static NTSTATUS_T NTAPI HookNtOpenFile(void *handle, unsigned access, void *oa, void *iosb,
                                       unsigned share, unsigned options)
{
    NTSTATUS_T r = g_realNtOpenFile(handle, access, oa, iosb, share, options);
    LogNtObjectName("NtOpenFile", oa, r);
    return r;
}

static NTSTATUS_T NTAPI HookNtDeviceIoControlFile(void *h, void *event, void *apc, void *ctx,
                                                   void *iosb, unsigned code, void *inbuf,
                                                   unsigned inlen, void *outbuf, unsigned outlen)
{
    NTSTATUS_T r = g_realNtDeviceIoControlFile(h, event, apc, ctx, iosb, code, inbuf,
                                               inlen, outbuf, outlen);
    if (g_nt_logged < 80) {
        char line[224];
        char *p = line;
        g_nt_logged++;
        p = Put(p, "AYODANCE_SHIM  NtDeviceIoControlFile h=");
        p = PutHex(p, *(DWORD *)&h);
        p = Put(p, " code=");
        p = PutHex(p, code);
        p = Put(p, " in=");
        p = PutHex(p, inlen);
        p = Put(p, " out=");
        p = PutHex(p, outlen);
        p = Put(p, " -> ");
        p = PutHex(p, r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static void InstallNtFileHooks(void)
{
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    void *t;

    if (!ntdll) return;
    t = (void *)GetProcAddress(ntdll, "NtCreateFile");
    g_realNtCreateFile = (pfnNtCreateFile)MakeTrampolineVar(t);
    if (g_realNtCreateFile) PatchExport(ntdll, "NtCreateFile", (void *)HookNtCreateFile);
    t = (void *)GetProcAddress(ntdll, "NtOpenFile");
    g_realNtOpenFile = (pfnNtOpenFile)MakeTrampolineVar(t);
    if (g_realNtOpenFile) PatchExport(ntdll, "NtOpenFile", (void *)HookNtOpenFile);
    t = (void *)GetProcAddress(ntdll, "NtDeviceIoControlFile");
    g_realNtDeviceIoControlFile = (pfnNtDeviceIoControlFile)MakeTrampolineVar(t);
    if (g_realNtDeviceIoControlFile)
        PatchExport(ntdll, "NtDeviceIoControlFile", (void *)HookNtDeviceIoControlFile);
    LogRaw(g_realNtCreateFile && g_realNtOpenFile && g_realNtDeviceIoControlFile ?
           "AYODANCE_SHIM  nt file hooks installed\n" :
           "AYODANCE_SHIM  nt file hooks trampoline failed\n");
}


/* ------------------------------------------------------ pDevice unwrapping --
 * Audition wraps IDirect3DDevice9 in its own object and passes the wrapper
 * to d3dx9_43.  Capture the genuine device via Direct3DCreate9->CreateDevice
 * vtable hook, and at the six D3DX texture-create exports substitute it
 * whenever the incoming pDevice does not belong to d3d9.dll.  Env gates:
 * AYODANCE_UNWRAP (log+scan), AYODANCE_UNWRAP_SUB (also substitute). */
extern "C" { DWORD g_real_device = 0; DWORD g_orig_create_device = 0; DWORD g_cd_ppdev = 0; }
extern "C" void OnDeviceCreatedC(void *device);
extern "C" void CreateDeviceThunk(void);

__asm__(
    ".text\n"
    ".globl _CreateDeviceThunk\n"
    "_CreateDeviceThunk:\n"
    "    movl 28(%esp), %eax\n"
    "    movl %eax, _g_cd_ppdev\n"
    "    movl _g_orig_create_device, %eax\n"
    "    call *%eax\n"
    "    pushl %eax\n"
    "    movl _g_cd_ppdev, %ecx\n"
    "    movl (%ecx), %eax\n"
    "    testl %eax, %eax\n"
    "    je 1f\n"
    "    movl %eax, _g_real_device\n"
    "    pushl %eax\n"
    "    call _OnDeviceCreatedC\n"
    "    addl $4, %esp\n"
    "1:\n"
    "    popl %eax\n"
    "    ret\n"
);

typedef void *(WINAPI *pfnDirect3DCreate9)(unsigned);

static pfnDirect3DCreate9 g_realDirect3DCreate9;
static HMODULE g_d3d9_handle;
static unsigned g_unwrap_logged;

static BOOL VtableInD3d9(void *obj)
{
    HMODULE mod = NULL;
    void *vt;
    if (!obj || IsBadReadPtr(obj, 4)) return FALSE;
    vt = *(void **)obj;
    if (!vt || IsBadReadPtr(vt, 4)) return FALSE;
    if (!g_d3d9_handle) g_d3d9_handle = GetModuleHandleA("d3d9.dll");
    if (!g_d3d9_handle) return FALSE;
    return GetModuleHandleExA(4, (LPCSTR)vt, &mod) && mod == g_d3d9_handle;
}

static void *UnwrapDevice(void *pdev, const char *what)
{
    static const unsigned offs[] = { 0, 4, 8, 0xC, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24, 0x28 };
    void *cand;
    unsigned i;
    char flag[8];
    BOOL substitute;

    if (!pdev) return pdev;
    {
        static unsigned genuine_logged;
        BOOL genuine = VtableInD3d9(pdev);
        if ((!genuine && g_unwrap_logged < 40) || (genuine && genuine_logged < 2)) {
            char line[224];
            char *p = line;
            if (genuine) genuine_logged++; else g_unwrap_logged++;
            p = Put(p, "AYODANCE_SHIM  d3dx ");
            p = Put(p, what);
            p = Put(p, genuine ? " pDevice(genuine)=" : " pDevice(WRAPPER?)=");
            p = PutHex(p, (DWORD)(ULONG_PTR)pdev);
            p = Put(p, " g_real=");
            p = PutHex(p, g_real_device);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
            LogBytes("pdev-bytes", (DWORD)(ULONG_PTR)pdev, 32);
        }
        if (genuine) return pdev;
    }

    for (i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
        cand = *(void **)((char *)pdev + offs[i]);
        if (cand && VtableInD3d9(cand)) {
            char line[192];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  unwrap found real@[+");
            p = PutHex(p, offs[i]);
            p = Put(p, "]=");
            p = PutHex(p, (DWORD)(ULONG_PTR)cand);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
            break;
        }
        cand = NULL;
    }
    if (!cand && g_real_device) cand = (void *)(ULONG_PTR)g_real_device;
    if (!cand) return pdev;

    substitute = GetEnvironmentVariableA("AYODANCE_UNWRAP_SUB", flag, sizeof(flag)) != 0;
    if (substitute) {
        OutputDebugStringA("AYODANCE_SHIM  pDevice substituted\n");
        return cand;
    }
    OutputDebugStringA("AYODANCE_SHIM  pDevice would substitute (log-only)\n");
    return pdev;
}

static void *WINAPI HookDirect3DCreate9(unsigned sdk)
{
    void *r = g_realDirect3DCreate9(sdk);
    {
        char flag[8];
        if (!GetEnvironmentVariableA("AYODANCE_UNWRAP_CD", flag, sizeof(flag)))
            return r; /* vtable patch broke device creation; scan-only for now */
    }
    if (r) {
        void **vtbl = *(void ***)r;
        DWORD old;
        /* Idempotency: Direct3DCreate9 may be called repeatedly.  Never
         * capture our own thunk as the original (recursion / jump to a
         * corrupted target), and never patch a copied vtable whose slot
         * does not point into d3d9.dll itself. */
        if (!IsBadReadPtr(vtbl, 17 * 4)) {
            if (vtbl[16] == (void *)CreateDeviceThunk) {
                LogRaw("AYODANCE_SHIM  CreateDevice vtable already hooked (orig kept)\n");
            } else {
                HMODULE mod = NULL;
                HMODULE d3d9m = GetModuleHandleA("d3d9.dll");
                BOOL in_d3d9 = d3d9m &&
                    GetModuleHandleExA(4, (LPCSTR)vtbl[16], &mod) && mod == d3d9m;
                if (!in_d3d9) {
                    char line[192];
                    char *p = line;
                    p = Put(p, "AYODANCE_SHIM  CreateDevice vtable[16] not in d3d9 (");
                    p = PutHex(p, (DWORD)(ULONG_PTR)vtbl[16]);
                    p = Put(p, "); hook skipped\n");
                    *p = 0;
                    LogRaw(line);
                } else {
                    if (!g_orig_create_device)
                        g_orig_create_device = (DWORD)(ULONG_PTR)vtbl[16];
                    if (g_orig_create_device != (DWORD)(ULONG_PTR)CreateDeviceThunk) {
                        VirtualProtect(&vtbl[16], 4, PAGE_READWRITE, &old);
                        vtbl[16] = (void *)CreateDeviceThunk;
                        VirtualProtect(&vtbl[16], 4, old, &old);
                        FlushInstructionCache(GetCurrentProcess(), &vtbl[16], 4);
                        LogRaw("AYODANCE_SHIM  CreateDevice vtable hook installed\n");
                    }
                }
            }
        }
    }
    return r;
}

typedef int (WINAPI *pfnD3dxTex3)(void *, const void *, void **);
typedef int (WINAPI *pfnD3dxTex4)(void *, const void *, unsigned, void **);
typedef int (WINAPI *pfnD3dxTex8)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void **);
typedef int (WINAPI *pfnD3dxTex14)(void *, const void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void *, void **);
typedef int (WINAPI *pfnD3dxTex15)(void *, const void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void *, void **);
typedef int (WINAPI *pfnD3dxTex8b)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void **);

static pfnD3dxTex3 g_realTexFileA, g_realTexFileW;
static pfnD3dxTex4 g_realTexMem;
static pfnD3dxTex14 g_realTexFileExA, g_realTexFileExW;
static pfnD3dxTex15 g_realTexMemEx;
static pfnD3dxTex8b g_realTexCreate;

static int WINAPI HookTexFileA(void *dev, const void *src, void **out)
{
    dev = UnwrapDevice(dev, "CreateTextureFromFileA");
    return g_realTexFileA(dev, src, out);
}

static int WINAPI HookTexFileW(void *dev, const void *src, void **out)
{
    dev = UnwrapDevice(dev, "CreateTextureFromFileW");
    return g_realTexFileW(dev, src, out);
}

static int WINAPI HookTexMem(void *dev, const void *data, unsigned size, void **out)
{
    dev = UnwrapDevice(dev, "CreateTextureFromFileInMemory");
    return g_realTexMem(dev, data, size, out);
}

static int WINAPI HookTexFileExA(void *dev, const void *src, unsigned a1, unsigned a2, unsigned a3,
                                 unsigned a4, unsigned a5, unsigned a6, unsigned a7, unsigned a8,
                                 unsigned a9, void *a10, void *a11, void **out)
{
    dev = UnwrapDevice(dev, "CreateTextureFromFileExA");
    return g_realTexFileExA(dev, src, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, out);
}

static int WINAPI HookTexFileExW(void *dev, const void *src, unsigned a1, unsigned a2, unsigned a3,
                                 unsigned a4, unsigned a5, unsigned a6, unsigned a7, unsigned a8,
                                 unsigned a9, void *a10, void *a11, void **out)
{
    dev = UnwrapDevice(dev, "CreateTextureFromFileExW");
    return g_realTexFileExW(dev, src, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, out);
}

static int WINAPI HookTexMemEx(void *dev, const void *data, unsigned size, unsigned a1, unsigned a2,
                               unsigned a3, unsigned a4, unsigned a5, unsigned a6, unsigned a7,
                               unsigned a8, unsigned a9, void *a10, void *a11, void **out)
{
    dev = UnwrapDevice(dev, "CreateTextureFromFileInMemoryEx");
    return g_realTexMemEx(dev, data, size, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, out);
}

static int WINAPI HookTexCreate(void *dev, unsigned w, unsigned h, unsigned levels, unsigned usage,
                                unsigned fmt, unsigned pool, void **out)
{
    dev = UnwrapDevice(dev, "CreateTexture");
    return g_realTexCreate(dev, w, h, levels, usage, fmt, pool, out);
}


/* ------------------------------------------------- TRACE_D3D lifecycle ----
 * Log-only COM lifecycle tracking (AYODANCE_TRACE_D3D=1): device creation,
 * Reset, Release, stateblock creation and Apply, LightEnable -- each log
 * line carries this, args, result and caller EIP, then forwards unchanged.
 * Device/stateblock vtable indices verified against Wine's d3d9.h:
 *   IDirect3D9::CreateDevice = 16
 *   IDirect3DDevice9: Release 2, Reset 16, LightEnable 53,
 *                     CreateStateBlock 59, BeginStateBlock 60, EndStateBlock 61
 *   IDirect3DStateBlock9: Release 2, Apply 5
 * Purpose: tell whether post-login Apply/LightEnable run on the current
 * device or on a released / pre-Reset generation. */
typedef struct {
    void *ptr;
    DWORD first_t;
    DWORD last_release_t;
    LONG last_ref;
    unsigned resets;
    BOOL released;
} DevTrack;

typedef struct {
    void *ptr;
    void *parent;
    DWORD created_t;
    BOOL invalidated;
    BOOL released;
} SbTrack;

static DevTrack g_devs[16];
static unsigned g_dev_count;
static SbTrack g_sbs[64];
static unsigned g_sb_count;
static DWORD g_trace_t0;
static unsigned g_trace_logged;
static void *g_patched_dev_vtbl;
static void *g_patched_sb_vtbl;

typedef unsigned (WINAPI *pfnDevRel)(void *);
typedef int (WINAPI *pfnDevReset)(void *, void *);
typedef int (WINAPI *pfnDevLightEnable)(void *, unsigned, int);
typedef int (WINAPI *pfnDevCreateSB)(void *, unsigned, void **);
typedef int (WINAPI *pfnDevBeginSB)(void *);
typedef int (WINAPI *pfnDevEndSB)(void *, void **);
typedef int (WINAPI *pfnSbApply)(void *);

static pfnDevRel g_o_dev_release;
static pfnDevReset g_o_dev_reset;
static pfnDevLightEnable g_o_dev_light;
static pfnDevCreateSB g_o_dev_csb;
static pfnDevBeginSB g_o_dev_bsb;
static pfnDevEndSB g_o_dev_esb;
typedef int (WINAPI *pfnDevSetStream)(void *, unsigned, void *, unsigned, unsigned);
typedef int (WINAPI *pfnDevSetIndices)(void *, void *);
static pfnDevSetStream g_o_dev_setstream;
static pfnDevSetIndices g_o_dev_setindices;
static pfnDevRel g_o_sb_release;
static pfnSbApply g_o_sb_apply;

static BOOL TraceEnabled(void)
{
    static int on = -1;
    char flag[8];
    if (on < 0)
        on = GetEnvironmentVariableA("AYODANCE_TRACE_D3D", flag, sizeof(flag)) ? 1 : 0;
    return on != 0;
}

static DWORD TraceNow(void)
{
    if (!g_trace_t0) g_trace_t0 = GetTickCount();
    return GetTickCount() - g_trace_t0;
}

static void TraceLog(const char *what, void *self, DWORD a1, DWORD a2, DWORD res, DWORD caller)
{
    char line[256];
    if (!TraceEnabled()) return;
    char *p = line;
    if (g_trace_logged++ >= 600) return;
    p = Put(p, "AYODANCE_SHIM  trace ");
    p = Put(p, what);
    p = Put(p, " this=");
    p = PutHex(p, (DWORD)(ULONG_PTR)self);
    p = Put(p, " a1=");
    p = PutHex(p, a1);
    p = Put(p, " a2=");
    p = PutHex(p, a2);
    p = Put(p, " res=");
    p = PutHex(p, res);
    p = Put(p, " caller=");
    p = PutHex(p, caller);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

static DevTrack *FindDev(void *ptr, BOOL create)
{
    unsigned i;
    for (i = 0; i < g_dev_count; i++)
        if (g_devs[i].ptr == ptr) return &g_devs[i];
    if (!create || g_dev_count >= 16) return NULL;
    g_devs[g_dev_count].ptr = ptr;
    g_devs[g_dev_count].first_t = TraceNow();
    g_devs[g_dev_count].last_release_t = 0;
    g_devs[g_dev_count].last_ref = -1;
    g_devs[g_dev_count].resets = 0;
    g_devs[g_dev_count].released = FALSE;
    return &g_devs[g_dev_count++];
}

static const char *ClassOfDevice(void *ptr, void **parent_out, BOOL *inv_out)
{
    DevTrack *found = NULL, *latest = NULL;
    unsigned i;
    for (i = 0; i < g_dev_count; i++) {
        if (g_devs[i].ptr == ptr) found = &g_devs[i];
        if (!g_devs[i].released &&
            (!latest || g_devs[i].first_t >= latest->first_t))
            latest = &g_devs[i];
    }
    if (parent_out) *parent_out = found ? found->ptr : NULL;
    if (inv_out) *inv_out = FALSE;
    if (!found) return "unknown";
    if (found->released) return "RELEASED";
    if (found != latest) return "STALE";
    if (found->resets) return "CURRENT(post-reset)";
    return "CURRENT";
}

static void PatchVtableSlot(void *vtbl, unsigned slot, void *hook)
{
    DWORD old;
    void **slotp = (void **)((char *)vtbl + slot * sizeof(void *));
    VirtualProtect(slotp, 4, PAGE_READWRITE, &old);
    *slotp = hook;
    VirtualProtect(slotp, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), slotp, 4);
}

static void InstallSbHooks(void *sb);

/* Reset-unpin pin modes (port of the Rust pin_mode/reset_unpin_*):
 * 0=off 1=full 2=login-only (first 120s) 3=reset-unpin (default).
 * Mode 3 pins normally until the DirectInput release-path
 * Unacquire opens the unpin window; during the window device
 * Releases pass through (so Audition's teardown can complete)
 * while HELD_FLOOR_N shim AddRefs keep the refcount from reaching
 * 0 mid-cleanup. The window closes on the next device Present,
 * swapchain Present, or OnDeviceCreated; held refs are then
 * released via the original Release, stopping as soon as a
 * release returns <= 1 so a reused device can never drop 1->0.
 * (Soaks #22-#33R: no cushion dies at the first internal release;
 * a single held ref dies same-ms; 2000 carries the whole
 * teardown. The underlying event is a server-disconnect
 * shutdown, not a mid-session graphics reset.) */
static int g_pin_mode = -1;
static DWORD g_pin_t0;
static volatile int g_unpin_window;
static void *g_held_dev;
static unsigned g_held_count;
#define HELD_FLOOR_N 2000

static int PinMode(void)
{
    if (g_pin_mode < 0) {
        char buf[16];
        DWORD n;
        g_pin_t0 = GetTickCount();
        n = GetEnvironmentVariableA("AYODANCE_PIN_MODE", buf, (DWORD)sizeof(buf));
        if (n >= 3 && !strncmp(buf, "off", 3)) g_pin_mode = 0;
        else if (n >= 10 && !strncmp(buf, "login-only", 10)) g_pin_mode = 2;
        else if (n >= 11 && !strncmp(buf, "reset-unpin", 11)) g_pin_mode = 3;
        else if (n >= 4 && !strncmp(buf, "full", 4)) g_pin_mode = 1;
        else if (!EnvDefaultOn("AYODANCE_PINDEVICE", "AYODANCE_NO_PINDEVICE")) g_pin_mode = 0;
        else g_pin_mode = 3;
        {
            char line[160];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  device pin mode=");
            p = PutHex(p, (DWORD)g_pin_mode);
            p = Put(p, " (0=off 1=full 2=login-only 3=reset-unpin)\n");
            *p = 0;
            LogRaw(line);
        }
    }
    return g_pin_mode;
}

static void ResetUnpinOpen(DWORD caller)
{
    void *dev;
    unsigned held_ref = 0;
    unsigned i;
    if (g_unpin_window) return;
    g_unpin_window = 1;
    dev = (void *)(ULONG_PTR)*(DWORD *)(ULONG_PTR)0x03C33CF0;
    if (dev && !IsBadReadPtr(dev, 4)) {
        void **vt = *(void ***)dev;
        if (vt && !IsBadReadPtr(vt, 8) && vt[1]) {
            typedef unsigned (WINAPI *pfnAddRefFn)(void *);
            for (i = 0; i < HELD_FLOOR_N; i++) {
                held_ref = ((pfnAddRefFn)vt[1])(dev);
                g_held_count++;
                if (!held_ref) break;
            }
            g_held_dev = dev;
        }
    }
    {
        char line[256];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI reset-unpin window OPEN caller=");
        p = PutHex(p, caller);
        p = Put(p, " held_dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_held_dev);
        p = Put(p, " held_ref_now=");
        p = PutHex(p, held_ref);
        p = Put(p, " held_count=");
        p = PutHex(p, g_held_count);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
        FlushLog();
    }
}

static void ResetUnpinClose(const char *reason)
{
    if (!g_unpin_window) return;
    g_unpin_window = 0;
    {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI reset-unpin window CLOSED via ");
        p = Put(p, reason);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    if (g_held_dev && g_held_count && g_o_dev_release) {
        void *dev = g_held_dev;
        unsigned count = g_held_count;
        unsigned iters = 0;
        unsigned r = 0;
        g_held_dev = NULL;
        g_held_count = 0;
        while (iters < count) {
            r = g_o_dev_release(dev);
            iters++;
            if (r <= 1) break;
        }
        {
            char line[256];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  DI reset-unpin held refs released dev=");
            p = PutHex(p, (DWORD)(ULONG_PTR)dev);
            p = Put(p, " iters=");
            p = PutHex(p, iters);
            p = Put(p, " of=");
            p = PutHex(p, count);
            p = Put(p, " final_ref=");
            p = PutHex(p, r);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
    }
    FlushLog();
}

typedef int (WINAPI *pfnDevPresent)(void *, const void *, const void *, void *, const void *);
typedef pfnDevPresent pfnSwapPresent;
static pfnDevPresent g_o_dev_present;
static pfnSwapPresent g_o_swap_present;
static void *g_patched_swap_vtbl;

static int WINAPI HookDevPresent(void *self, const void *src, const void *dst,
                                 void *hwnd_override, const void *restrict)
{
    int r = g_o_dev_present(self, src, dst, hwnd_override, restrict);
    if (g_unpin_window) ResetUnpinClose("Present");
    return r;
}

static int WINAPI HookSwapPresent(void *self, const void *src, const void *dst,
                                  void *hwnd_override, const void *restrict)
{
    int r = g_o_swap_present(self, src, dst, hwnd_override, restrict);
    if (g_unpin_window) ResetUnpinClose("SwapChainPresent");
    return r;
}

/* Retrieve swapchain 0 via device vtable slot 14 (GetSwapChain)
 * and patch its slot 3 (Present). The AddRef from GetSwapChain is
 * balanced with a direct Release after patching. Wine vtable
 * slots verified against d3d9.h: Release=2, GetSwapChain=14,
 * Reset=16, Present=17; swapchain Present=3. */
static void InstallSwapchainHook(void *device)
{
    void **vtbl;
    void *sc = NULL;
    void **svtbl;
    int hr;
    typedef int (WINAPI *pfnGetSwapChain)(void *, unsigned, void **);
    typedef unsigned (WINAPI *pfnReleaseFn)(void *);
    if (!device || IsBadReadPtr(device, 4)) return;
    vtbl = *(void ***)device;
    if (!vtbl || IsBadReadPtr(vtbl, 15 * 4) || !vtbl[14]) return;
    hr = ((pfnGetSwapChain)vtbl[14])(device, 0, &sc);
    if (hr < 0 || !sc || IsBadReadPtr(sc, 4)) {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  swapchain hook skip hr=");
        p = PutHex(p, (DWORD)hr);
        p = Put(p, " sc=");
        p = PutHex(p, (DWORD)(ULONG_PTR)sc);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
        return;
    }
    svtbl = *(void ***)sc;
    if (!svtbl || IsBadReadPtr(svtbl, 10 * 4)) return;
    if ((void *)svtbl == g_patched_swap_vtbl) {
        ((pfnReleaseFn)svtbl[2])(sc);
        return;
    }
    g_o_swap_present = (pfnSwapPresent)svtbl[3];
    PatchVtableSlot(svtbl, 3, (void *)HookSwapPresent);
    g_patched_swap_vtbl = svtbl;
    ((pfnReleaseFn)svtbl[2])(sc);
    {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  swapchain Present hook installed sc=");
        p = PutHex(p, (DWORD)(ULONG_PTR)sc);
        p = Put(p, " hr=");
        p = PutHex(p, (DWORD)hr);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
}

static unsigned WINAPI HookDevRelease(void *self)
{
    int mode = PinMode();
    int pin_active = mode == 1 ||
                     (mode == 2 && GetTickCount() - g_pin_t0 < 120000) ||
                     (mode == 3 && !g_unpin_window);
    unsigned r;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    if (pin_active && self && !IsBadReadPtr(self, 4)) {
        /* Keep the d3d9 device object alive across Audition's transition
         * release-to-zero: AddRef first so the forwarded Release never
         * reaches 0.  Audition reuses the same device object afterwards
         * (its global is never updated to a new device in traces). */
        void **vt = *(void ***)self;
        static unsigned pinned_logged;
        if (vt && !IsBadReadPtr(vt, 8) && vt[1]) {
            typedef unsigned (WINAPI *pfnAddRef)(void *);
            ((pfnAddRef)vt[1])(self);
            if (pinned_logged++ < 8)
                OutputDebugStringA("AYODANCE_SHIM  device pinned (pre-AddRef)\n");
        }
    }
    r = g_o_dev_release(self);
    if (mode == 3 && g_unpin_window) {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI reset-unpin Release passthrough dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)self);
        p = Put(p, " ref=");
        p = PutHex(p, r);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    if (r == 0 && !IsBadReadPtr((void *)(ULONG_PTR)0x03C33CF0, 4) &&
        *(DWORD *)(ULONG_PTR)0x03C33CF0 == (DWORD)(ULONG_PTR)self) {
        /* Audition's wrapper CreateDevice skips creation when the global is
         * non-null (0x52DC54).  The global still points at this just-freed
         * device; clear it so the next wrapper CreateDevice really creates
         * a replacement instead of reusing freed memory. */
        *(DWORD *)(ULONG_PTR)0x03C33CF0 = 0;
        OutputDebugStringA("AYODANCE_SHIM  device global nulled on final release\n");
    }
    DevTrack *d = FindDev(self, TRUE);
    if (d) {
        d->last_release_t = TraceNow();
        d->last_ref = (LONG)r;
        if (r == 0) d->released = TRUE;
    }
    TraceLog("Device.Release", self, r, 0, r,
             (DWORD)(ULONG_PTR)__builtin_return_address(0));
    return r;
}

static int WINAPI HookDevReset(void *self, void *params)
{
    int r = g_o_dev_reset(self, params);
    DevTrack *d = FindDev(self, TRUE);
    unsigned i;
    if (d) d->resets++;
    for (i = 0; i < g_sb_count; i++)
        if (g_sbs[i].parent == self && !g_sbs[i].released)
            g_sbs[i].invalidated = TRUE;
    TraceLog("Device.Reset", self, (DWORD)(ULONG_PTR)params, 0, (DWORD)r,
             (DWORD)(ULONG_PTR)__builtin_return_address(0));
    return r;
}

static int WINAPI HookDevLightEnable(void *self, unsigned idx, int enable)
{
    int r = g_o_dev_light(self, idx, (unsigned)enable);
    if (TraceEnabled()) {
        char line[320];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  trace Device.LightEnable this=");
        p = PutHex(p, (DWORD)(ULONG_PTR)self);
        p = Put(p, " idx=");
        p = PutHex(p, idx);
        p = Put(p, " enable=");
        p = PutHex(p, (DWORD)enable);
        p = Put(p, " class=");
        p = Put(p, ClassOfDevice(self, NULL, NULL));
        p = Put(p, " res=");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        if (g_trace_logged++ < 600) LogRaw(line);
    }
    return r;
}

static void RecordSb(void *sb, void *parent)
{
    unsigned i;
    if (!sb) return;
    for (i = 0; i < g_sb_count; i++)
        if (g_sbs[i].ptr == sb) return;
    if (g_sb_count >= 64) return;
    g_sbs[g_sb_count].ptr = sb;
    g_sbs[g_sb_count].parent = parent;
    g_sbs[g_sb_count].created_t = TraceNow();
    g_sbs[g_sb_count].invalidated = FALSE;
    g_sbs[g_sb_count].released = FALSE;
    g_sb_count++;
    InstallSbHooks(sb);
}

static int WINAPI HookDevCreateSB(void *self, unsigned type, void **out)
{
    int r = g_o_dev_csb(self, type, out);
    if (r >= 0 && out && *out) RecordSb(*out, self);
    TraceLog("Device.CreateStateBlock", self, type,
             out ? (DWORD)(ULONG_PTR)*out : 0, (DWORD)r,
             (DWORD)(ULONG_PTR)__builtin_return_address(0));
    return r;
}

static int WINAPI HookDevBeginSB(void *self)
{
    int r = g_o_dev_bsb(self);
    TraceLog("Device.BeginStateBlock", self, 0, 0, (DWORD)r,
             (DWORD)(ULONG_PTR)__builtin_return_address(0));
    return r;
}

static int WINAPI HookDevEndSB(void *self, void **out)
{
    int r = g_o_dev_esb(self, out);
    if (r >= 0 && out && *out) RecordSb(*out, self);
    TraceLog("Device.EndStateBlock", self,
             out ? (DWORD)(ULONG_PTR)*out : 0, 0, (DWORD)r,
             (DWORD)(ULONG_PTR)__builtin_return_address(0));
    return r;
}

static int WINAPI HookSbApply(void *self)
{
    void *parent = NULL;
    BOOL inv = FALSE;
    const char *cls;
    int r = g_o_sb_apply(self);
    if (!TraceEnabled()) return r;
    if (self && !IsBadReadPtr((char *)self + 0xC, 4))
        parent = *(void **)((char *)self + 0xC);
    cls = ClassOfDevice(parent, NULL, &inv);
    {
        unsigned i;
        for (i = 0; i < g_sb_count; i++)
            if (g_sbs[i].ptr == self) { inv = g_sbs[i].invalidated; break; }
    }
    {
        char line[384];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  trace StateBlock.Apply sb=");
        p = PutHex(p, (DWORD)(ULONG_PTR)self);
        p = Put(p, " parent(+0xC)=");
        p = PutHex(p, (DWORD)(ULONG_PTR)parent);
        p = Put(p, " class=");
        p = Put(p, cls);
        p = Put(p, inv ? " invalidated=1" : " invalidated=0");
        p = Put(p, " res=");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        if (g_trace_logged++ < 600 || inv || cls[0] != 'C')
            LogRaw(line);
    }
    return r;
}

static unsigned WINAPI HookSbRelease(void *self)
{
    unsigned r = g_o_sb_release(self);
    unsigned i;
    for (i = 0; i < g_sb_count; i++)
        if (g_sbs[i].ptr == self && r == 0) g_sbs[i].released = TRUE;
    TraceLog("StateBlock.Release", self, r, 0, r,
             (DWORD)(ULONG_PTR)__builtin_return_address(0));
    return r;
}

static void InstallSbHooks(void *sb)
{
    void **vtbl;
    if (!sb || IsBadReadPtr(sb, 4)) return;
    vtbl = *(void ***)sb;
    if (!vtbl || vtbl == g_patched_sb_vtbl || IsBadReadPtr(vtbl, 6 * 4)) return;
    g_o_sb_release = (pfnDevRel)vtbl[2];
    g_o_sb_apply = (pfnSbApply)vtbl[5];
    PatchVtableSlot(vtbl, 2, (void *)HookSbRelease);
    PatchVtableSlot(vtbl, 5, (void *)HookSbApply);
    g_patched_sb_vtbl = vtbl;
    OutputDebugStringA("AYODANCE_SHIM  stateblock vtable hooks installed\n");
}


static void *UnwrapBuffer(void *buf, const char *what)
{
    static unsigned logged;
    void *inner = NULL;
    char flag[8];
    BOOL substitute;

    if (!buf) return buf;
    if (VtableInD3d9(buf)) return buf;
    if (!IsBadReadPtr(buf, 4)) inner = *(void **)buf;
    substitute = GetEnvironmentVariableA("AYODANCE_UNWRAP_SUB", flag, sizeof(flag)) != 0;
    if (inner && VtableInD3d9(inner)) {
        if (logged++ < 20) {
            char line[224];
            char *q = line;
            q = Put(q, "AYODANCE_SHIM  unwrap buffer via +0 at ");
            q = Put(q, what);
            q = Put(q, " buf=");
            q = PutHex(q, (DWORD)(ULONG_PTR)buf);
            q = Put(q, " inner=");
            q = PutHex(q, (DWORD)(ULONG_PTR)inner);
            q = Put(q, substitute ? " SUBSTITUTED\n" : " (log-only)\n");
            *q = 0;
            LogRaw(line);
        }
        return substitute ? inner : buf;
    }
    if ((DWORD)(ULONG_PTR)buf < 0x10000 || IsBadReadPtr((char *)buf + 0x8C, 4)) {
        if (logged++ < 20) {
            char line[224];
            char *q = line;
            q = Put(q, "AYODANCE_SHIM  bogus buffer at ");
            q = Put(q, what);
            q = Put(q, " buf=");
            q = PutHex(q, (DWORD)(ULONG_PTR)buf);
            q = Put(q, substitute ? " -> NULL\n" : " (log-only)\n");
            *q = 0;
            LogRaw(line);
        }
        return substitute ? NULL : buf;
    }
    return buf;
}

static int WINAPI HookDevSetStream(void *self, unsigned stream, void *buffer,
                                   unsigned offset, unsigned stride)
{
    buffer = UnwrapBuffer(buffer, "SetStreamSource");
    return g_o_dev_setstream(self, stream, buffer, offset, stride);
}

static int WINAPI HookDevSetIndices(void *self, void *buffer)
{
    buffer = UnwrapBuffer(buffer, "SetIndices");
    return g_o_dev_setindices(self, buffer);
}

static void InstallDeviceHooks(void *device)
{
    void **vtbl;
    if (!device || IsBadReadPtr(device, 4)) return;
    vtbl = *(void ***)device;
    if (!vtbl || vtbl == g_patched_dev_vtbl || IsBadReadPtr(vtbl, 105 * 4)) return;
    g_o_dev_release = (pfnDevRel)vtbl[2];
    g_o_dev_present = (pfnDevPresent)vtbl[17];
    g_o_dev_reset = (pfnDevReset)vtbl[16];
    g_o_dev_light = (pfnDevLightEnable)vtbl[53];
    g_o_dev_csb = (pfnDevCreateSB)vtbl[59];
    g_o_dev_bsb = (pfnDevBeginSB)vtbl[60];
    g_o_dev_esb = (pfnDevEndSB)vtbl[61];
    PatchVtableSlot(vtbl, 2, (void *)HookDevRelease);
    PatchVtableSlot(vtbl, 17, (void *)HookDevPresent);
    PatchVtableSlot(vtbl, 16, (void *)HookDevReset);
    PatchVtableSlot(vtbl, 53, (void *)HookDevLightEnable);
    PatchVtableSlot(vtbl, 59, (void *)HookDevCreateSB);
    PatchVtableSlot(vtbl, 60, (void *)HookDevBeginSB);
    PatchVtableSlot(vtbl, 61, (void *)HookDevEndSB);
    g_o_dev_setstream = (pfnDevSetStream)vtbl[100];
    g_o_dev_setindices = (pfnDevSetIndices)vtbl[104];
    PatchVtableSlot(vtbl, 100, (void *)HookDevSetStream);
    PatchVtableSlot(vtbl, 104, (void *)HookDevSetIndices);
    g_patched_dev_vtbl = vtbl;
    OutputDebugStringA("AYODANCE_SHIM  device vtable trace hooks installed\n");
    InstallSwapchainHook(device);
}

extern "C" void OnDeviceCreatedC(void *device)
{
    DevTrack *d;
    if (!device) return;
    if (g_unpin_window) ResetUnpinClose("CreateDevice");
    if (!TraceEnabled()) { InstallDeviceHooks(device); return; }
    d = FindDev(device, TRUE);
    if (d) {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  trace Device.Created dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)device);
        p = Put(p, " t=");
        p = PutHex(p, TraceNow());
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    InstallDeviceHooks(device);
}


/* ------------------------------------------- TRACE_D3D export log hooks --
 * Log-only forwarders on wined3d exports that mark lifecycle transitions.
 * Plus a watcher thread that tracks Audition's device global
 * ([0x3C33CF0]) across recreations without touching CreateDevice. */
typedef int (WINAPI *pfnW3dApply)(void *, void *);
typedef int (WINAPI *pfnW3dReset)(void *, void *);

static pfnW3dApply g_realW3dApply;
static pfnW3dReset g_realW3dReset;

static int WINAPI HookW3dApply(void *sb, void *dev)
{
    int r = g_realW3dApply(sb, dev);
    if (TraceEnabled()) {
        DWORD gdev = 0, gdev_w3d = 0;
        char line[320];
        char *q = line;
        if (!IsBadReadPtr((void *)(ULONG_PTR)0x03C33CF0, 4)) {
            gdev = *(DWORD *)(ULONG_PTR)0x03C33CF0;
            if (gdev && !IsBadReadPtr((void *)(ULONG_PTR)(gdev + 0x74), 4))
                gdev_w3d = *(DWORD *)(ULONG_PTR)(gdev + 0x74);
        }
        q = Put(q, "AYODANCE_SHIM  trace wined3d_apply sb=");
        q = PutHex(q, (DWORD)(ULONG_PTR)sb);
        q = Put(q, " dev=");
        q = PutHex(q, (DWORD)(ULONG_PTR)dev);
        q = Put(q, " gdev=");
        q = PutHex(q, gdev);
        q = Put(q, " gdev.w3d(+0x74)=");
        q = PutHex(q, gdev_w3d);
        q = Put(q, dev == (void *)(ULONG_PTR)gdev_w3d ? " MATCH" :
                dev == (void *)(ULONG_PTR)gdev ? " MATCH-RAW" : " MISMATCH");
        q = Put(q, " res=");
        q = PutHex(q, (DWORD)r);
        q = Put(q, " caller=");
        q = PutHex(q, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *q++ = '\n';
        *q = 0;
        LogRaw(line);
    }
    return r;
}

static int WINAPI HookW3dReset(void *dev, void *params)
{
    int r = g_realW3dReset(dev, params);
    if (TraceEnabled()) {
        DevTrack *d = FindDev(dev, TRUE);
        unsigned i;
        if (d) d->resets++;
        for (i = 0; i < g_sb_count; i++)
            if (!g_sbs[i].released) g_sbs[i].invalidated = TRUE;
        TraceLog("wined3d.Reset", dev, (DWORD)(ULONG_PTR)params, 0, (DWORD)r,
                 (DWORD)(ULONG_PTR)__builtin_return_address(0));
    }
    return r;
}

static DWORD WINAPI TracePoll(LPVOID lp)
{
    DWORD last = 0;
    (void)lp;
    /* Runs for the process lifetime: without TRACE this thread is now the
     * zero-env path that installs device hooks (pinning etc.) on first
     * sighting of the genuine device; logging stays TRACE-gated. */
    for (;;) {
        DWORD gdev = 0;
        if (!IsBadReadPtr((void *)(ULONG_PTR)0x03C33CF0, 4))
            gdev = *(DWORD *)(ULONG_PTR)0x03C33CF0;
        if (!gdev && last) {
            char line[128];
            char *q = line;
            q = Put(q, "AYODANCE_SHIM  trace device-global ");
            q = PutHex(q, last);
            q = Put(q, " -> NULL (released)\n");
            *q = 0;
            if (TraceEnabled()) LogRaw(line);
            last = 0;
        }
        if (gdev && !IsBadReadPtr((void *)(ULONG_PTR)0x03C6AE40, 4) &&
            !IsBadReadPtr((void *)(ULONG_PTR)gdev, 4)) {
            /* Find Audition's copied device vtable inside its wrapper object
             * (a dword equal to the genuine vtable) and patch the same slots
             * there -- Audition calls through the copy, bypassing our hooks
             * on the genuine vtable. */
            static DWORD wrap_patched_for;
            DWORD wrap0 = *(DWORD *)(ULONG_PTR)0x03C6AE40;
            if (wrap0 && wrap0 != wrap_patched_for &&
                !IsBadReadPtr((void *)(ULONG_PTR)wrap0, 0x600)) {
                void *genuine_vtbl = *(void **)(ULONG_PTR)gdev;
                unsigned off;
                for (off = 0; off < 0x600; off += 4) {
                    if (*(void **)(ULONG_PTR)(wrap0 + off) == genuine_vtbl) {
                        char line[192];
                        char *q = line;
                        q = Put(q, "AYODANCE_SHIM  wrapper vtable copy found wrap=");
                        q = PutHex(q, wrap0);
                        q = Put(q, " off=");
                        q = PutHex(q, off);
                        *q++ = '\n';
                        *q = 0;
                        if (TraceEnabled()) LogRaw(line);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 2, (void *)HookDevRelease);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 16, (void *)HookDevReset);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 53, (void *)HookDevLightEnable);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 59, (void *)HookDevCreateSB);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 60, (void *)HookDevBeginSB);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 61, (void *)HookDevEndSB);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 100, (void *)HookDevSetStream);
                        PatchVtableSlot((void *)(ULONG_PTR)(wrap0 + off), 104, (void *)HookDevSetIndices);
                        wrap_patched_for = wrap0;
                        break;
                    }
                }
                if (wrap_patched_for != wrap0 && g_o_dev_setstream) {
                    /* Fallback: the copy may live in a separate allocation
                     * referenced from the wrapper; anchor on its slot-100
                     * function pointer value instead. */
                    for (off = 0x190; off < 0x600; off += 4) {
                        if (*(void **)(ULONG_PTR)(wrap0 + off) ==
                            (void *)g_o_dev_setstream) {
                            char line[192];
                            char *q = line;
                            void *copybase = (void *)(ULONG_PTR)(wrap0 + off - 100 * 4);
                            q = Put(q, "AYODANCE_SHIM  wrapper copy anchor found wrap=");
                            q = PutHex(q, wrap0);
                            q = Put(q, " copy=");
                            q = PutHex(q, (DWORD)(ULONG_PTR)copybase);
                            *q++ = '\n';
                            *q = 0;
                            if (TraceEnabled()) LogRaw(line);
                            PatchVtableSlot(copybase, 2, (void *)HookDevRelease);
                            PatchVtableSlot(copybase, 16, (void *)HookDevReset);
                            PatchVtableSlot(copybase, 53, (void *)HookDevLightEnable);
                            PatchVtableSlot(copybase, 59, (void *)HookDevCreateSB);
                            PatchVtableSlot(copybase, 60, (void *)HookDevBeginSB);
                            PatchVtableSlot(copybase, 61, (void *)HookDevEndSB);
                            PatchVtableSlot(copybase, 100, (void *)HookDevSetStream);
                            PatchVtableSlot(copybase, 104, (void *)HookDevSetIndices);
                            wrap_patched_for = wrap0;
                            break;
                        }
                    }
                }
            }
        }
        if (gdev && !IsBadReadPtr((void *)(ULONG_PTR)0x03C6AE40, 4)) {
            /* [[0x3C6AE40]+0] is Audition's own renderer-object sub-pointer
             * (e.g. the "MeshShader" object at fault sites), NOT a stale
             * genuine IDirect3DDevice9*.  Overwriting it with the genuine
             * device corrupts Audition's C++ dispatch: its slot-9 call
             * (this,0,arg) then lands in Wine GetCreationParameters with a
             * NULL out-param (wined3d+0xCF20F write to 0).  Log-only by
             * default; AYODANCE_FIX_WRAPPER_INNER=1 restores the old write
             * for A/B comparisons. */
            static int fix_inner = -1;
            DWORD wrap = *(DWORD *)(ULONG_PTR)0x03C6AE40;
            if (fix_inner < 0) {
                char flag[8];
                fix_inner = GetEnvironmentVariableA("AYODANCE_FIX_WRAPPER_INNER",
                                                    flag, sizeof(flag)) ? 1 : 0;
            }
            if (wrap && !IsBadReadPtr((void *)(ULONG_PTR)wrap, 4)) {
                DWORD inner = *(DWORD *)(ULONG_PTR)wrap;
                if (inner != gdev) {
                    static unsigned stale_logged;
                    if (stale_logged++ < 20) {
                        char line[256];
                        char *q = line;
                        q = Put(q, "AYODANCE_SHIM  trace wrapper-inner differs wrap=");
                        q = PutHex(q, wrap);
                        q = Put(q, " inner=");
                        q = PutHex(q, inner);
                        q = Put(q, " gdev=");
                        q = PutHex(q, gdev);
                        q = Put(q, fix_inner ? " -> fixing (AYODANCE_FIX_WRAPPER_INNER=1)\n"
                                             : " (log-only; overwrite disabled by default)\n");
                        *q = 0;
                        if (TraceEnabled()) LogRaw(line);
                    }
                    if (fix_inner) *(DWORD *)(ULONG_PTR)wrap = gdev;
                }
            }
        }
        if (gdev && gdev != last) {
            char line[192];
            char *q = line;
            DevTrack *d = FindDev((void *)(ULONG_PTR)gdev, TRUE);
            q = Put(q, "AYODANCE_SHIM  trace device-global ");
            q = PutHex(q, last);
            q = Put(q, " -> ");
            q = PutHex(q, gdev);
            q = Put(q, " known=");
            q = PutHex(q, d ? 1 : 0);
            *q++ = '\n';
            *q = 0;
            if (TraceEnabled()) LogRaw(line);
            InstallDeviceHooks((void *)(ULONG_PTR)gdev);
            last = gdev;
        }
        Sleep(20);
    }
    return 0;
}

static void InstallTraceHooks(void)
{
    static BOOL done;
    HMODULE w3d;
    void *t;

    if (done) return;
    done = TRUE;
    /* Device watcher + hooks install unconditionally (zero-env play);
     * TRACE_D3D only turns on their logging. */

    /* wined3d export patching is opt-in (AYODANCE_TRACE_W3D=1): the builtin
     * relay-thunk entry does not present a plain (sb,dev) stack layout to
     * the hook (dev arrived as the d3d9 caller's return address) and the
     * first Apply corrupted the return path (pin-clean run died at a
     * wined3d .rdata address 3 ms after the first apply log).  Device
     * vtable tracing above covers lifecycle without touching exports. */
    {
        char flag[8];
        if (GetEnvironmentVariableA("AYODANCE_TRACE_W3D", flag, sizeof(flag))) {
            w3d = GetModuleHandleA("wined3d.dll");
            if (!w3d) w3d = LoadLibraryA("wined3d.dll");
            if (w3d) {
                t = (void *)GetProcAddress(w3d, "wined3d_stateblock_apply");
                g_realW3dApply = (pfnW3dApply)MakeTrampolineVar(t);
                if (g_realW3dApply)
                    PatchExport(w3d, "wined3d_stateblock_apply", (void *)HookW3dApply);
                t = (void *)GetProcAddress(w3d, "wined3d_device_reset");
                g_realW3dReset = (pfnW3dReset)MakeTrampolineVar(t);
                if (g_realW3dReset)
                    PatchExport(w3d, "wined3d_device_reset", (void *)HookW3dReset);
            }
        }
    }
    CreateThread(NULL, 0, TracePoll, NULL, 0, NULL);
    LogRaw("AYODANCE_SHIM  device watcher installed (wined3d exports opt-in)\n");
}

static void InstallD3dxUnwrap(void)
{
    static BOOL done;
    HMODULE dx, d3d9m;
    void *t;
    char flag[8];

    if (done) return;
    done = TRUE;
    if (!GetEnvironmentVariableA("AYODANCE_UNWRAP", flag, sizeof(flag)))
        return;

    d3d9m = GetModuleHandleA("d3d9.dll");
    if (!d3d9m) d3d9m = LoadLibraryA("d3d9.dll");
    if (d3d9m) {
        g_d3d9_handle = d3d9m;
        t = (void *)GetProcAddress(d3d9m, "Direct3DCreate9");
        g_realDirect3DCreate9 = (pfnDirect3DCreate9)MakeTrampolineVar(t);
        if (g_realDirect3DCreate9)
            PatchExport(d3d9m, "Direct3DCreate9", (void *)HookDirect3DCreate9);
    }

    dx = GetModuleHandleA("d3dx9_43.dll");
    if (!dx) dx = LoadLibraryA("d3dx9_43.dll");
    if (!dx) {
        LogRaw("AYODANCE_SHIM  d3dx9_43 unavailable for unwrap hooks\n");
        return;
    }
    t = (void *)GetProcAddress(dx, "D3DXCreateTextureFromFileA");
    g_realTexFileA = (pfnD3dxTex3)MakeTrampolineVar(t);
    if (g_realTexFileA) PatchExport(dx, "D3DXCreateTextureFromFileA", (void *)HookTexFileA);
    t = (void *)GetProcAddress(dx, "D3DXCreateTextureFromFileW");
    g_realTexFileW = (pfnD3dxTex3)MakeTrampolineVar(t);
    if (g_realTexFileW) PatchExport(dx, "D3DXCreateTextureFromFileW", (void *)HookTexFileW);
    t = (void *)GetProcAddress(dx, "D3DXCreateTextureFromFileInMemory");
    g_realTexMem = (pfnD3dxTex4)MakeTrampolineVar(t);
    if (g_realTexMem) PatchExport(dx, "D3DXCreateTextureFromFileInMemory", (void *)HookTexMem);
    t = (void *)GetProcAddress(dx, "D3DXCreateTextureFromFileExA");
    g_realTexFileExA = (pfnD3dxTex14)MakeTrampolineVar(t);
    if (g_realTexFileExA) PatchExport(dx, "D3DXCreateTextureFromFileExA", (void *)HookTexFileExA);
    t = (void *)GetProcAddress(dx, "D3DXCreateTextureFromFileExW");
    g_realTexFileExW = (pfnD3dxTex14)MakeTrampolineVar(t);
    if (g_realTexFileExW) PatchExport(dx, "D3DXCreateTextureFromFileExW", (void *)HookTexFileExW);
    t = (void *)GetProcAddress(dx, "D3DXCreateTextureFromFileInMemoryEx");
    g_realTexMemEx = (pfnD3dxTex15)MakeTrampolineVar(t);
    if (g_realTexMemEx) PatchExport(dx, "D3DXCreateTextureFromFileInMemoryEx", (void *)HookTexMemEx);
    t = (void *)GetProcAddress(dx, "D3DXCreateTexture");
    g_realTexCreate = (pfnD3dxTex8b)MakeTrampolineVar(t);
    if (g_realTexCreate) PatchExport(dx, "D3DXCreateTexture", (void *)HookTexCreate);

    {
        char line[256];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  d3dx unwrap hooks: FA=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexFileA);
        p = Put(p, " FW=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexFileW);
        p = Put(p, " MEM=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexMem);
        p = Put(p, " EXA=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexFileExA);
        p = Put(p, " EXW=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexFileExW);
        p = Put(p, " MEMEX=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexMemEx);
        p = Put(p, " C=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realTexCreate);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    LogPtrModule("iat-d4b538", *(DWORD *)(ULONG_PTR)0x00D4B538);
}

static void InstallXignFileHooks(void)
{
    static BOOL done;
    HMODULE k, adv;
    void *t;

    if (done) return;
    done = TRUE;

    k = GetModuleHandleA("kernel32.dll");
    if (k) {
        t = (void *)GetProcAddress(k, "CreateFileA");
        g_realCreateFileA = (pfnCreateFileA)MakeTrampolineVar(t);
        if (g_realCreateFileA) PatchExport(k, "CreateFileA", (void *)HookCreateFileA);
        t = (void *)GetProcAddress(k, "CreateFileW");
        g_realCreateFileW = (pfnCreateFileW)MakeTrampolineVar(t);
        if (g_realCreateFileW) PatchExport(k, "CreateFileW", (void *)HookCreateFileW);
        t = (void *)GetProcAddress(k, "VirtualAlloc");
        g_realVirtualAlloc = (pfnVirtualAlloc)MakeTrampolineVar(t);
        if (g_realVirtualAlloc) PatchExport(k, "VirtualAlloc", (void *)HookVirtualAlloc);
        t = (void *)GetProcAddress(k, "DeviceIoControl");
        g_realDeviceIoControl = (pfnDeviceIoControl)MakeTrampolineVar(t);
        if (g_realDeviceIoControl) PatchExport(k, "DeviceIoControl", (void *)HookDeviceIoControl);
    }

    adv = GetModuleHandleA("advapi32.dll");
    if (!adv) adv = LoadLibraryA("advapi32.dll");
    if (adv) {
        t = (void *)GetProcAddress(adv, "OpenSCManagerA");
        g_realOpenSCManagerA = (pfnOpenSCManagerA)MakeTrampolineVar(t);
        if (g_realOpenSCManagerA) PatchExport(adv, "OpenSCManagerA", (void *)HookOpenSCManagerA);
        t = (void *)GetProcAddress(adv, "CreateServiceA");
        g_realCreateServiceA = (pfnCreateServiceA)MakeTrampolineVar(t);
        if (g_realCreateServiceA) PatchExport(adv, "CreateServiceA", (void *)HookCreateServiceA);
        t = (void *)GetProcAddress(adv, "StartServiceA");
        g_realStartServiceA = (pfnStartServiceA)MakeTrampolineVar(t);
        if (g_realStartServiceA) PatchExport(adv, "StartServiceA", (void *)HookStartServiceA);
        t = (void *)GetProcAddress(adv, "OpenServiceA");
        g_realOpenServiceA = (pfnOpenServiceA)MakeTrampolineVar(t);
        if (g_realOpenServiceA) PatchExport(adv, "OpenServiceA", (void *)HookOpenServiceA);
    }
    InstallNtFileHooks();
    {
        char line[256];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  filehooks CFa=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realCreateFileA);
        p = Put(p, " CFw=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realCreateFileW);
        p = Put(p, " DIO=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realDeviceIoControl);
        p = Put(p, " OSCM=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realOpenSCManagerA);
        p = Put(p, " CSV=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realCreateServiceA);
        p = Put(p, " SSV=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realStartServiceA);
        p = Put(p, " OSV=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realOpenServiceA);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
}

/* getsockopt / ioctlsocket / WSAIoctl logging on the login socket state
 * machine: SO_ERROR after FD_CONNECT, FIONREAD polls, and extension-function
 * (ConnectEx etc.) resolution would each explain a stalled hello. */
typedef int (WINAPI *pfnGetSockOpt)(UINT_PTR, int, int, char *, int *);
typedef int (WINAPI *pfnWsaIoctl)(UINT_PTR, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *, void *);

static pfnGetSockOpt g_realGetSockOpt;
static pfnWsaIoctl g_realWsaIoctl;
static unsigned g_sockopt_logged;

static int WINAPI HookGetSockOpt(UINT_PTR s, int level, int optname, char *optval, int *optlen)
{
    int r = g_realGetSockOpt(s, level, optname, optval, optlen);
    if (level == 1 && g_sockopt_logged < 60) { /* SOL_SOCKET */
        char line[192];
        char *p = line;
        g_sockopt_logged++;
        p = Put(p, "AYODANCE_SHIM  getsockopt sock=");
        p = PutHex(p, (DWORD)s);
        p = Put(p, " opt=");
        p = PutHex(p, (DWORD)optname);
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)r);
        if (r == 0 && optval && optlen && *optlen >= 4 && !IsBadReadPtr(optval, 4)) {
            p = Put(p, " val=");
            p = PutHex(p, *(DWORD *)optval);
        }
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static int WINAPI HookWsaIoctl(UINT_PTR s, DWORD code, void *inbuf, DWORD inlen,
                                void *outbuf, DWORD outlen, DWORD *done, void *ovl, void *comp)
{
    int r = g_realWsaIoctl(s, code, inbuf, inlen, outbuf, outlen, done, ovl, comp);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    (void)s;
    if (InClientImage(caller) && g_sockopt_logged < 80) {
        char line[256];
        char *p = line;
        g_sockopt_logged++;
        p = Put(p, "AYODANCE_SHIM  WSAIoctl code=");
        p = PutHex(p, code);
        if (code == 0xC8000006 && inbuf && inlen >= 16 && !IsBadReadPtr(inbuf, 16)) {
            const unsigned char *g = (const unsigned char *)inbuf;
            unsigned i;
            p = Put(p, " guid=");
            for (i = 0; i < 16; i++) {
                static const char d[] = "0123456789ABCDEF";
                *p++ = d[(g[i] >> 4) & 0xF];
                *p++ = d[g[i] & 0xF];
            }
        }
        p = Put(p, " -> ");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}


static pfnIoctlSocket g_realIoctlSocketHook;

static int WINAPI HookIoctlSocket(UINT_PTR s, LONG cmd, ULONG *arg)
{
    int r = g_realIoctlSocketHook(s, cmd, arg);
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    unsigned i;
    for (i = 0; i < g_sync_sock_count; i++) {
        if (g_sync_socks[i] == s && InClientImage(caller) && g_sockopt_logged < 90) {
            char line[192];
            char *q = line;
            g_sockopt_logged++;
            q = Put(q, "AYODANCE_SHIM  ioctlsocket sock=");
            q = PutHex(q, (DWORD)s);
            q = Put(q, " cmd=");
            q = PutHex(q, (DWORD)cmd);
            q = Put(q, " arg=");
            q = PutHex(q, arg && !IsBadReadPtr(arg, 4) ? *arg : 0xFFFFFFFF);
            q = Put(q, " -> ");
            q = PutHex(q, (DWORD)r);
            *q++ = '\n';
            *q = 0;
            LogRaw(line);
            break;
        }
    }
    return r;
}

static void InstallNetLogShim(void)
{
    static BOOL done;
    HMODULE w;
    void *t;
    char flag[8];

    if (done) return;
    done = TRUE;
    if (!GetEnvironmentVariableA("AYODANCE_NETLOG", flag, sizeof(flag)))
        return;
    w = GetModuleHandleA("WS2_32.dll");
    if (!w) return;
    t = (void *)GetProcAddress(w, "send");
    LogBytes("prologue-send", (DWORD)(ULONG_PTR)t, 16);
    g_realSend = (pfnSockSendRecv)MakeTrampolineVar(t);
    if (g_realSend) PatchExport(w, "send", (void *)HookSend);
    t = (void *)GetProcAddress(w, "recv");
    LogBytes("prologue-recv", (DWORD)(ULONG_PTR)t, 16);
    g_realRecv = (pfnSockSendRecv)MakeTrampolineVar(t);
    if (g_realRecv) PatchExport(w, "recv", (void *)HookRecv);
    t = (void *)GetProcAddress(w, "WSASend");
    LogBytes("prologue-WSASend", (DWORD)(ULONG_PTR)t, 16);
    g_realWsaSend = (pfnWsaSend)MakeTrampolineVar(t);
    if (g_realWsaSend) PatchExport(w, "WSASend", (void *)HookWsaSend);
    t = (void *)GetProcAddress(w, "WSARecv");
    LogBytes("prologue-WSARecv", (DWORD)(ULONG_PTR)t, 16);
    g_realWsaRecv = (pfnWsaRecv)MakeTrampolineVar(t);
    if (g_realWsaRecv) PatchExport(w, "WSARecv", (void *)HookWsaRecv);
    t = (void *)GetProcAddress(w, "sendto");
    g_realSendTo = (pfnSendTo)MakeTrampolineVar(t);
    if (g_realSendTo) PatchExport(w, "sendto", (void *)HookSendTo);
    t = (void *)GetProcAddress(w, "recvfrom");
    g_realRecvFrom = (pfnRecvFrom)MakeTrampolineVar(t);
    if (g_realRecvFrom) PatchExport(w, "recvfrom", (void *)HookRecvFrom);
    t = (void *)GetProcAddress(w, "WSASendTo");
    g_realWsaSendTo = (pfnWsaSendTo)MakeTrampolineVar(t);
    if (g_realWsaSendTo) PatchExport(w, "WSASendTo", (void *)HookWsaSendTo);
    t = (void *)GetProcAddress(w, "WSARecvFrom");
    g_realWsaRecvFrom = (pfnWsaRecvFrom)MakeTrampolineVar(t);
    if (g_realWsaRecvFrom) PatchExport(w, "WSARecvFrom", (void *)HookWsaRecvFrom);
    t = (void *)GetProcAddress(w, "ioctlsocket");
    g_realIoctlSocketHook = (pfnIoctlSocket)MakeTrampolineVar(t);
    if (g_realIoctlSocketHook) PatchExport(w, "ioctlsocket", (void *)HookIoctlSocket);
    t = (void *)GetProcAddress(w, "getsockopt");
    g_realGetSockOpt = (pfnGetSockOpt)MakeTrampolineVar(t);
    if (g_realGetSockOpt) PatchExport(w, "getsockopt", (void *)HookGetSockOpt);
    t = (void *)GetProcAddress(w, "WSAIoctl");
    g_realWsaIoctl = (pfnWsaIoctl)MakeTrampolineVar(t);
    if (g_realWsaIoctl) PatchExport(w, "WSAIoctl", (void *)HookWsaIoctl);
    {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  sockethooks GSO=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realGetSockOpt);
        p = Put(p, " IOC=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realIoctlSocketHook);
        p = Put(p, " WSAIOC=");
        p = PutHex(p, (DWORD)(ULONG_PTR)g_realWsaIoctl);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    LogRaw((g_realSend && g_realRecv && g_realWsaSend && g_realWsaRecv) ?
           "AYODANCE_SHIM  netlog hooks installed\n" :
           "AYODANCE_SHIM  netlog trampoline failed\n");
}


/* ------------------------------------------------------------ fake XIGNCODE --
 * The ZCWAVE wrapper globals (3C4EC4C/50/54/64/70) stay zero because x3.xem
 * never initializes under Wine, the client treats SysEnter/XigncodeInit as
 * failed, and -- hypothesis -- the net thread then never sends its hello.
 * Point every slot at a stub that reports success, force the two decision
 * jumps taken, and set the init-result global.  Env-gated: AYODANCE_FAKE_XIGN=1. */
static unsigned g_fake_xign_calls;

/* Wrapper CC2F10 calls the target with two stack args and no caller cleanup
 * (pop esi follows), so the target cleans 8 bytes: stdcall. */
/* Zero-stack-arg callback (e.g. the g58 slot invoked at 0xCC2E71 with no
 * pushes): a plain ret, returns 1. */
static int WINAPI StubRet0(void)
{
    return 1;
}

static void InstallExitIatHooks(void);
static unsigned g_hb_calls;

/* Fault-free readability check (VirtualQuery instead of
 * IsBadReadPtr): probing a bad pointer such as the small-int
 * service id that arrives as `b` on heartbeat calls faults in
 * kernel32, where our VEH would intercept the probe and corrupt
 * registers. VirtualQuery never faults. Also rejects anything
 * below 0x10000 outright (service ids, lengths, flags). */
static BOOL PtrOk(const void *ptr, unsigned len, BOOL write)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD addr = (DWORD)(ULONG_PTR)ptr;
    DWORD base_prot;

    if (addr < 0x10000) return FALSE;
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi))) return FALSE;
    if (mbi.State != MEM_COMMIT) return FALSE;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return FALSE;
    if (write) {
        base_prot = mbi.Protect & 0xFF;
        if (base_prot != PAGE_READWRITE && base_prot != PAGE_WRITECOPY &&
            base_prot != PAGE_EXECUTE_READWRITE &&
            base_prot != PAGE_EXECUTE_WRITECOPY)
            return FALSE;
    }
    return addr + len > addr &&
           addr + len <= (DWORD)(ULONG_PTR)mbi.BaseAddress + (DWORD)mbi.RegionSize;
}

static int WINAPI FakeXignStub(int a, void *b)
{
    if (g_fake_xign_calls < 200) {
        char line[192];
        char *p = line;
        g_fake_xign_calls++;
        p = Put(p, "AYODANCE_SHIM  FakeXignStub call=");
        p = PutHex(p, g_fake_xign_calls);
        p = Put(p, " ret=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        p = Put(p, " a0=");
        p = PutHex(p, (DWORD)a);
        p = Put(p, " a1=");
        p = PutHex(p, (DWORD)(ULONG_PTR)b);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    {
        DWORD av = (DWORD)a;
        /* Heartbeat-style call: first arg is the address of a slot
         * in the fake-globals struct (login calls never look like
         * this). Capture request state, flush immediately, and
         * snapshot the NETLOG ring so the triggering packet
         * survives whatever the caller does next. Keep the slot
         * pointing at this logging stub for the first 20 such
         * calls so the cadence stays visible; only then swap in
         * the silent StubRet0. */
        if (av >= 0x03C4EC00 && av < 0x03C4ED00) {
            unsigned hb_no = ++g_hb_calls;
            if (hb_no <= 20) {
                DWORD ret = (DWORD)(ULONG_PTR)__builtin_return_address(0);
                char line[224];
                char *p = line;
                p = Put(p, "AYODANCE_SHIM  hb call=");
                p = PutHex(p, hb_no);
                p = Put(p, " ret=");
                p = PutHex(p, ret);
                p = Put(p, " a0=");
                p = PutHex(p, av);
                p = Put(p, " a1=");
                p = PutHex(p, (DWORD)(ULONG_PTR)b);
                p = Put(p, " slot=");
                if (PtrOk((void *)(ULONG_PTR)av, 4, FALSE))
                    p = PutHex(p, *(DWORD *)(ULONG_PTR)av);
                else
                    p = Put(p, "unreadable");
                *p++ = '\n';
                *p = 0;
                LogRaw(line);
                LogBytes("hb-globals", av - 0x40, 0xC0);
                LogBytes("hb-caller", ret - 0x60, 0xC0);
                LogBytes("hb-stack", (DWORD)(ULONG_PTR)&a - 0x20, 0x80);
                InstallExitIatHooks();
                FlushLog();
                DumpNetRing("hb-stub");
                FlushLog();
            }
            if (hb_no > 20 && PtrOk((void *)(ULONG_PTR)av, 4, TRUE))
                *(void **)(ULONG_PTR)av = (void *)(ULONG_PTR)StubRet0;
        }
    }
    {
        static unsigned char fake_session[0x200];
        static BOOL session_ready;
        if (!session_ready) {
            unsigned i;
            session_ready = TRUE;
            for (i = 0; i < sizeof(fake_session) / sizeof(void *); i++)
                ((void **)fake_session)[i] = (void *)(ULONG_PTR)FakeXignStub;
        }
        if (b && PtrOk(b, 4, FALSE)) {
            void *inner = *(void **)b;
            DWORD iv = (DWORD)(ULONG_PTR)inner;
            if (inner && iv >= 0x03C4EC00 && iv < 0x03C4ED00 &&
                PtrOk(inner, 4, TRUE))
                *(void **)inner = (void *)(ULONG_PTR)StubRet0;
            else if (PtrOk(b, 4, TRUE))
                *(void **)b = fake_session;
        }
    }
    if (g_fake_xign_calls >= 12) {
        /* Arm single-stepping: traces CC2CE0 from here to the crash site. */
        __asm__ volatile("pushfl; orl $0x100, (%esp); popfl");
    }
    return 1;
}


static void WriteFakeGlobals(void)
{
    DWORD stub = (DWORD)(ULONG_PTR)FakeXignStub;
    *(DWORD *)(ULONG_PTR)0x03C4EC64 = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC54 = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC4C = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC70 = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC5C = (DWORD)(ULONG_PTR)StubRet0;
    *(DWORD *)(ULONG_PTR)0x03C4EC6C = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC58 = (DWORD)(ULONG_PTR)StubRet0;
    *(DWORD *)(ULONG_PTR)0x03C4EC60 = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC68 = stub;
    *(DWORD *)(ULONG_PTR)0x03D02510 = 1;
}

/* 0xCC2F90 runs right before SysEnter, after Themida has unpacked.  Hook its
 * entry (steal push ebp; mov ebp,esp; sub esp,0x418 = 9 bytes) and write the
 * fake globals there, every call: deterministic, no .bss race. */
extern "C" { DWORD g_cc2f90_back = 0; }
extern "C" void Cc2f90GlobalsC(void);
extern "C" void Cc2f90Thunk(void);

__asm__(
    ".text\n"
    ".globl _Cc2f90Thunk\n"
    "_Cc2f90Thunk:\n"
    "    call _Cc2f90GlobalsC\n"
    "    pushl %ebp\n"
    "    movl %esp, %ebp\n"
    "    subl $0x418, %esp\n"
    "    movl _g_cc2f90_back, %eax\n"
    "    jmp *%eax\n"
);

extern "C" void Cc2f90GlobalsC(void)
{
    static unsigned calls;
    WriteFakeGlobals();
    if (calls++ < 4)
        LogRaw("AYODANCE_SHIM  CC2F90 hook: fake globals written\n");
}


/* Hook the SysEnter wrapper entry itself: nothing runs between this hook and
 * the read of [0x3C4EC64], so fake globals cannot be zeroed in between.
 * Steal push ebp; mov ebp,esp; mov eax,[0x3C4EC64] (8 bytes). */
extern "C" { DWORD g_cc2f10_back = 0; }
extern "C" void Cc2f10Thunk(void);

__asm__(
    ".text\n"
    ".globl _Cc2f10Thunk\n"
    "_Cc2f10Thunk:\n"
    "    call _Cc2f90GlobalsC\n"
    "    pushl %ebp\n"
    "    movl %esp, %ebp\n"
    "    movl 0x03C4EC64, %eax\n"
    "    movl _g_cc2f10_back, %ecx\n"
    "    jmp *%ecx\n"
);

static void PatchCc2f10Entry(HMODULE exe)
{
    static BOOL done;
    DWORD site;
    unsigned char *code;
    DWORD old, rel;

    if (done || !exe) return;
    site = (DWORD)(ULONG_PTR)exe + (0x00CC2F10 - 0x00400000);
    code = (unsigned char *)(ULONG_PTR)site;
    if (IsBadReadPtr(code, 8) ||
        code[0] != 0x55 || code[1] != 0x8B || code[2] != 0xEC || code[3] != 0xA1)
        return;
    done = TRUE;
    g_cc2f10_back = site + 8;
    VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
    rel = (DWORD)(ULONG_PTR)Cc2f10Thunk - site - 5;
    code[0] = 0xE9;
    code[1] = (unsigned char)rel;
    code[2] = (unsigned char)(rel >> 8);
    code[3] = (unsigned char)(rel >> 16);
    code[4] = (unsigned char)(rel >> 24);
    code[5] = 0x90; code[6] = 0x90; code[7] = 0x90;
    VirtualProtect(code, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 16);
    LogRaw("AYODANCE_SHIM  CC2F10 hook installed\n");
}


/* Callsite hook at 0xCC2D5C (call CC2F10): replace rel32 with jmp to a thunk
 * that writes fake globals then jumps to the real wrapper.  Nothing runs
 * between the thunk and the wrapper's read of [0x3C4EC64]. */
extern "C" { DWORD g_cc2f10_addr = 0; DWORD g_cc2f10_ret = 0; }
extern "C" void Cc2f10CallThunk(void);

__asm__(
    ".text\n"
    ".globl _Cc2f10CallThunk\n"
    "_Cc2f10CallThunk:\n"
    "    call _Cc2f90GlobalsC\n"
    "    movl _g_cc2f10_ret, %eax\n"
    "    pushl %eax\n"
    "    movl _g_cc2f10_addr, %eax\n"
    "    jmp *%eax\n"
);

static void PatchCc2f10Callsite(HMODULE exe)
{
    static BOOL done;
    DWORD site;
    unsigned char *code;
    DWORD old, rel;
    char line[160];
    char *p = line;

    if (done || !exe) return;
    site = (DWORD)(ULONG_PTR)exe + (0x00CC2D5C - 0x00400000);
    code = (unsigned char *)(ULONG_PTR)site;
    if (IsBadReadPtr(code, 5)) return;
    if (code[0] == 0xE9) { done = TRUE; return; } /* already ours */
    if (code[0] != 0xE8) return;                  /* not unpacked yet */

    done = TRUE;
    g_cc2f10_addr = (DWORD)(ULONG_PTR)exe + (0x00CC2F10 - 0x00400000);
    g_cc2f10_ret = site + 5;
    VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
    rel = (DWORD)(ULONG_PTR)Cc2f10CallThunk - site - 5;
    code[0] = 0xE9;
    code[1] = (unsigned char)rel;
    code[2] = (unsigned char)(rel >> 8);
    code[3] = (unsigned char)(rel >> 16);
    code[4] = (unsigned char)(rel >> 24);
    VirtualProtect(code, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 16);

    p = Put(p, "AYODANCE_SHIM  CC2D5C callsite hook installed\n");
    *p = 0;
    LogRaw(line);
}

/* Watchdog: Themida appears to restore the CC2F10 entry patch.  Re-verify
 * both patch sites on every poll iteration and re-apply when reverted. */
static void VerifyXignPatches(HMODULE exe)
{
    static unsigned rev10, revcall;
    DWORD site10, sitecall;
    unsigned char *c10, *ccall;
    DWORD old, rel;
    char line[192];
    char *p = line;

    if (!exe) return;
    site10 = (DWORD)(ULONG_PTR)exe + (0x00CC2F10 - 0x00400000);
    sitecall = (DWORD)(ULONG_PTR)exe + (0x00CC2D5C - 0x00400000);
    c10 = (unsigned char *)(ULONG_PTR)site10;
    ccall = (unsigned char *)(ULONG_PTR)sitecall;

    if (!IsBadReadPtr(c10, 4) && c10[0] == 0x55 && c10[1] == 0x8B && c10[2] == 0xEC) {
        g_cc2f10_back = site10 + 8;
        VirtualProtect(c10, 16, PAGE_EXECUTE_READWRITE, &old);
        rel = (DWORD)(ULONG_PTR)Cc2f10Thunk - site10 - 5;
        c10[0] = 0xE9;
        c10[1] = (unsigned char)rel;
        c10[2] = (unsigned char)(rel >> 8);
        c10[3] = (unsigned char)(rel >> 16);
        c10[4] = (unsigned char)(rel >> 24);
        c10[5] = 0x90; c10[6] = 0x90; c10[7] = 0x90;
        VirtualProtect(c10, 16, old, &old);
        FlushInstructionCache(GetCurrentProcess(), c10, 16);
        p = Put(p, "AYODANCE_SHIM  CC2F10 entry re-patched rev=");
        p = PutHex(p, ++rev10);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
        p = line;
    }
    if (!IsBadReadPtr(ccall, 5) && ccall[0] == 0xE8) {
        g_cc2f10_addr = site10;
        g_cc2f10_ret = sitecall + 5;
        VirtualProtect(ccall, 16, PAGE_EXECUTE_READWRITE, &old);
        rel = (DWORD)(ULONG_PTR)Cc2f10CallThunk - sitecall - 5;
        ccall[0] = 0xE9;
        ccall[1] = (unsigned char)rel;
        ccall[2] = (unsigned char)(rel >> 8);
        ccall[3] = (unsigned char)(rel >> 16);
        ccall[4] = (unsigned char)(rel >> 24);
        VirtualProtect(ccall, 16, old, &old);
        FlushInstructionCache(GetCurrentProcess(), ccall, 16);
        p = Put(p, "AYODANCE_SHIM  CC2D5C callsite re-patched rev=");
        p = PutHex(p, ++revcall);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
        p = line;
    }
}

static DWORD WINAPI FakeXignPoll(LPVOID lp)
{
    HMODULE exe;
    DWORD site;
    unsigned char *code;
    DWORD old, rel;
    unsigned i;
    (void)lp;

    exe = GetModuleHandleA(NULL);
    if (!exe) exe = GetModuleHandleA("Audition.exe");
    if (!exe) return 0;
    site = (DWORD)(ULONG_PTR)exe + (0x00CC2F90 - 0x00400000);
    code = (unsigned char *)(ULONG_PTR)site;

    for (i = 0; i < 800; i++) {
        PatchCc2f10Entry(exe);
        PatchCc2f10Callsite(exe);
        Install5940Stub();
        InstallExitIatHooks();
        InstallDinputHooks();
        if (i > 5) VerifyXignPatches(exe);
        if (!IsBadReadPtr(code, 9) &&
            code[0] == 0x55 && code[1] == 0x8B && code[2] == 0xEC &&
            code[3] == 0x81 && code[4] == 0xEC) {
            g_cc2f90_back = site + 9;
            VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
            rel = (DWORD)(ULONG_PTR)Cc2f90Thunk - site - 5;
            code[0] = 0xE9;
            code[1] = (unsigned char)rel;
            code[2] = (unsigned char)(rel >> 8);
            code[3] = (unsigned char)(rel >> 16);
            code[4] = (unsigned char)(rel >> 24);
            code[5] = 0x90; code[6] = 0x90; code[7] = 0x90; code[8] = 0x90;
            VirtualProtect(code, 16, old, &old);
            FlushInstructionCache(GetCurrentProcess(), code, 16);
            LogRaw("AYODANCE_SHIM  CC2F90 hook installed\n");
            return 0;
        }
        Sleep(10);
    }
    LogRaw("AYODANCE_SHIM  CC2F90 hook: prologue never appeared\n");
    return 0;
}

static void InstallFakeXign(void)
{
    static BOOL done;
    char flag[8];
    DWORD stub = (DWORD)(ULONG_PTR)FakeXignStub;
    HMODULE exe;

    if (!EnvDefaultOn("AYODANCE_FAKE_XIGN", "AYODANCE_NO_FAKE_XIGN"))
        return;
    exe = GetModuleHandleA(NULL);
    if (!exe) exe = GetModuleHandleA("Audition.exe");
    {
        static BOOL poll_started;
        if (!poll_started) {
            poll_started = TRUE;
            CreateThread(NULL, 0, FakeXignPoll, NULL, 0, NULL);
        }
    }

    *(DWORD *)(ULONG_PTR)0x03C4EC64 = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC54 = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC4C = stub;
    *(DWORD *)(ULONG_PTR)0x03C4EC70 = stub;
    *(DWORD *)(ULONG_PTR)0x03D02510 = 1;
    LogRaw("AYODANCE_SHIM  fake xigncode globals installed\n");
    (void)exe;

    (void)done;
    /* Force the post-unpack decision jumps: jne taken -> jmp taken.
     * Idempotent: a 0xEB byte means already patched (DllMain may run before
     * Themida unpacks, hence the retry on every call). */
    {
        static const DWORD sites[2] = { 0x00CC2D66, 0x00CC3796 };
        unsigned i;
        for (i = 0; i < 2; i++) {
            DWORD va = sites[i];
            unsigned char *code;
            DWORD old;
            char line[128];
            char *p = line;

            if (exe) va = va - 0x00400000 + (DWORD)(ULONG_PTR)exe;
            code = (unsigned char *)(ULONG_PTR)va;
            p = Put(p, "AYODANCE_SHIM  xign jump site ");
            p = PutHex(p, va);
            p = Put(p, " byte=");
            if (!IsBadReadPtr(code, 2)) {
                static const char d[] = "0123456789ABCDEF";
                *p++ = d[(code[0] >> 4) & 0xF];
                *p++ = d[code[0] & 0xF];
                p = Put(p, " ");
                *p++ = d[(code[1] >> 4) & 0xF];
                *p++ = d[code[1] & 0xF];
            } else p = Put(p, "unreadable");
            *p++ = '\n';
            *p = 0;
            LogRaw(line);

            if (!IsBadReadPtr(code, 2) && code[0] == 0x75) {
                VirtualProtect(code, 4, PAGE_EXECUTE_READWRITE, &old);
                code[0] = 0xEB; /* jne -> jmp (same rel8 target) */
                VirtualProtect(code, 4, old, &old);
                FlushInstructionCache(GetCurrentProcess(), code, 4);
                LogRaw("AYODANCE_SHIM  xign jump forced taken\n");
            }
        }
    }
}

/* Log who ends the process, then really end it.  Letting ExitProcess return
 * used to leave a half-shut-down client executing torn-down code, which
 * produced thousands of bogus access violations after the decision to quit
 * had already been made. */
static void WINAPI HookExitProcess(UINT code)
{
    static void (WINAPI *real_exit)(UINT);
    char line[128];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  ExitProcess(");
    p = PutHex(p, code);
    p = Put(p, ") from ");
    p = PutHex(p, caller);
    p = Put(p, " forwarding to RtlExitUserProcess\n");
    p = Put(p, "");
    *p = 0;
    LogRaw(line);
    LogBytes("exit-site", caller - 0x40, 0x90);
    LogAuditionStack("exit-stack");
    LogBytes("exit-caller-a", 0x00CC7010, 0xC0);
    LogBytes("exit-caller-b", 0x00CDF5E0, 0xC0);
    LogBytes("exit-caller-c", 0x00CC9900, 0x80);
    LogDword("cb70", 0x03C4EC70);
    LogDword("cb4c", 0x03C4EC4C);
    LogDword("cb50", 0x03C4EC50);
    LogDword("cb54", 0x03C4EC54);
    LogDword("xignresult2", 0x03D02510);
    LogBytes("crt-region", 0x00CDF5A0, 0x300);
    LogDword("iat-d4b1d4", 0x00D4B1D4);
    LogDword("iat-d4b1d8", 0x00D4B1D8);
    LogDword("iat-d4b1e0", 0x00D4B1E0);
    LogDword("iat-d4b254", 0x00D4B254);
    LogDword("iat-d4b268", 0x00D4B268);
    {
        DWORD t = *(DWORD *)(ULONG_PTR)0x00D4B1D8;
        if (t) LogBytes("iat-d4b1d8-target", t, 32);
        t = *(DWORD *)(ULONG_PTR)0x00D4B1E0;
        if (t) LogBytes("iat-d4b1e0-target", t, 32);
    }

    FlushLog();
    DumpNetRing("exitprocess");
    FlushLog();
    if (!real_exit)
        real_exit = (void (WINAPI *)(UINT))(ULONG_PTR)GetProcAddress(
                        GetModuleHandleA("ntdll.dll"), "RtlExitUserProcess");
    if (real_exit) real_exit(code);
    TerminateProcess(GetCurrentProcess(), code);
    for (;;) Sleep(1000);
}

/* ------------------------------------------------------------ IAT exit hooks --
 * The export-table patch above only catches GetProcAddress callers;
 * Audition (and its CRT) call ExitProcess/TerminateProcess/
 * RtlExitUserProcess through IAT slots, so patch those slots in the
 * importing modules (Audition.exe, kernel32, msvcrt when loaded). */
typedef BOOL (WINAPI *pfnTerminateProcess)(HANDLE, UINT);
typedef void (WINAPI *pfnRtlExitUserProcess)(UINT);
static pfnTerminateProcess g_realIatTerm;
static pfnRtlExitUserProcess g_realIatRtlExit;

static BOOL WINAPI HookTerminateProcess(HANDLE h, UINT code)
{
    char line[160];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  TerminateProcess(h=");
    p = PutHex(p, (DWORD)(ULONG_PTR)h);
    p = Put(p, " code=");
    p = PutHex(p, code);
    p = Put(p, ") from ");
    p = PutHex(p, caller);
    p = Put(p, " (IAT hook)\n");
    *p = 0;
    LogRaw(line);
    LogBytes("term-site", caller - 0x40, 0x90);
    LogAuditionStack("term-stack");
    FlushLog();
    DumpNetRing("terminateprocess");
    FlushLog();
    if (g_realIatTerm) return g_realIatTerm(h, code);
    return TerminateProcess(h, code);
}

static void WINAPI HookRtlExitUserProcess(UINT code)
{
    char line[128];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  RtlExitUserProcess(");
    p = PutHex(p, code);
    p = Put(p, ") from ");
    p = PutHex(p, caller);
    p = Put(p, " (IAT hook)\n");
    *p = 0;
    LogRaw(line);
    LogBytes("rtlexit-site", caller - 0x40, 0x90);
    LogAuditionStack("rtlexit-stack");
    FlushLog();
    DumpNetRing("rtlexituserprocess");
    FlushLog();
    if (g_realIatRtlExit) g_realIatRtlExit(code);
    for (;;) Sleep(1000);
}

/* ------------------------------------------------- wait + thread-exit hooks --
 * Diagnose the post-DestroyWindow park: log INFINITE waits entered
 * from the game image or dinput8 (the suspected thread join), and
 * replace FreeLibraryAndExitThread with a plain ExitThread. The
 * real unload path takes the loader lock and runs module detach
 * on the exiting thread; observed deadlock shape: dinput thread
 * inside FreeLibraryAndExitThread while the game thread waits
 * forever to join it. Skipping the unload leaks one module ref
 * per cycle (rare) but always lets the join complete. */
typedef DWORD (WINAPI *pfnWaitForSingleObjectDbg)(HANDLE, DWORD);
typedef DWORD (WINAPI *pfnWaitForMultipleObjectsDbg)(DWORD, const HANDLE *, BOOL, DWORD);
typedef DWORD (WINAPI *pfnWaitForMultipleObjectsExDbg)(DWORD, const HANDLE *, BOOL, DWORD, BOOL);
static pfnWaitForSingleObjectDbg g_realWaitSingleDbg;
static pfnWaitForMultipleObjectsDbg g_realWaitMultiDbg;
static pfnWaitForMultipleObjectsExDbg g_realWaitMultiExDbg;
static unsigned g_wait_log_count;

static BOOL WaitLogWorthy(DWORD caller)
{
    static HMODULE din8;
    static BOOL tried;
    HMODULE mod = NULL;

    if (InClientImage(caller)) return TRUE;
    if (!tried) {
        tried = TRUE;
        din8 = GetModuleHandleA("dinput8.dll");
    }
    if (!din8) return FALSE;
    return GetModuleHandleExA(4 | 0x00000002, (LPCSTR)(ULONG_PTR)caller, &mod) &&
           mod == din8;
}

static BOOL WaitLogGate(DWORD caller, DWORD timeout)
{
    if (timeout != INFINITE) return FALSE;
    if (!WaitLogWorthy(caller)) return FALSE;
    if (g_wait_log_count >= 200) return FALSE;
    g_wait_log_count++;
    return TRUE;
}

static DWORD WINAPI HookWaitForSingleObjectDbg(HANDLE h, DWORD timeout)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    BOOL logged = WaitLogGate(caller, timeout);
    DWORD r;

    if (logged) {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  WaitForSingleObject INFINITE h=");
        p = PutHex(p, (DWORD)(ULONG_PTR)h);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        p = Put(p, " tid=");
        p = PutHex(p, GetCurrentThreadId());
        p = Put(p, " ENTER\n");
        *p = 0;
        LogRaw(line);
    }
    r = g_realWaitSingleDbg ? g_realWaitSingleDbg(h, timeout) : 0xFFFFFFFFu;
    if (logged) {
        char line[128];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  WaitForSingleObject EXIT r=");
        p = PutHex(p, r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static DWORD WINAPI HookWaitForMultipleObjectsDbg(DWORD count, const HANDLE *handles,
                                                  BOOL alertable, DWORD timeout)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    BOOL logged = WaitLogGate(caller, timeout);
    DWORD r;

    if (logged) {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  WaitForMultipleObjects INFINITE n=");
        p = PutHex(p, count);
        p = Put(p, " h0=");
        if (handles && !IsBadReadPtr(handles, 4))
            p = PutHex(p, (DWORD)(ULONG_PTR)handles[0]);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        p = Put(p, " tid=");
        p = PutHex(p, GetCurrentThreadId());
        p = Put(p, " ENTER\n");
        *p = 0;
        LogRaw(line);
    }
    r = g_realWaitMultiDbg ? g_realWaitMultiDbg(count, handles, alertable, timeout)
                        : 0xFFFFFFFFu;
    if (logged) {
        char line[128];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  WaitForMultipleObjects EXIT r=");
        p = PutHex(p, r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static DWORD WINAPI HookWaitForMultipleObjectsExDbg(DWORD count, const HANDLE *handles,
                                                    BOOL alertable, DWORD timeout,
                                                    BOOL alertable2)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    BOOL logged = WaitLogGate(caller, timeout);
    DWORD r;

    if (logged) {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  WaitForMultipleObjectsEx INFINITE n=");
        p = PutHex(p, count);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        p = Put(p, " tid=");
        p = PutHex(p, GetCurrentThreadId());
        p = Put(p, " ENTER\n");
        *p = 0;
        LogRaw(line);
    }
    r = g_realWaitMultiExDbg
            ? g_realWaitMultiExDbg(count, handles, alertable, timeout, alertable2)
            : 0xFFFFFFFFu;
    if (logged) {
        char line[128];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  WaitForMultipleObjectsEx EXIT r=");
        p = PutHex(p, r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

static void WINAPI HookFreeLibraryAndExitThread(HMODULE m, UINT code)
{
    char line[192];
    char *p = line;
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);

    p = Put(p, "AYODANCE_SHIM  FreeLibraryAndExitThread(mod=");
    p = PutHex(p, (DWORD)(ULONG_PTR)m);
    p = Put(p, " code=");
    p = PutHex(p, code);
    p = Put(p, ") from ");
    p = PutHex(p, caller);
    p = Put(p, " tid=");
    p = PutHex(p, GetCurrentThreadId());
    p = Put(p, " REPLACED with ExitThread\n");
    *p = 0;
    LogRaw(line);
    LogPtrModule("freelibexit-mod", (DWORD)(ULONG_PTR)m);
    LogBytes("freelibexit-site", caller - 0x40, 0x90);
    FlushLog();
    DumpNetRing("freelibexit");
    FlushLog();
    ExitThread(code);
    for (;;) Sleep(1000);
}

typedef HANDLE (WINAPI *pfnCreateThreadDbg)(const void *, SIZE_T, const void *,
                                            void *, DWORD, DWORD *);
typedef DWORD (WINAPI *pfnMsgWaitExDbg)(DWORD, const HANDLE *, DWORD, DWORD, DWORD);
typedef DWORD (WINAPI *pfnMsgWaitDbg)(DWORD, const HANDLE *, BOOL, DWORD, DWORD);
static pfnCreateThreadDbg g_realCreateThreadDbg;
static pfnMsgWaitExDbg g_realMsgWaitExDbg;
static pfnMsgWaitDbg g_realMsgWaitDbg;
static HANDLE WINAPI HookCreateThreadDbg(const void *attr, SIZE_T stack_size,
                                         const void *start, void *param,
                                         DWORD flags, DWORD *tid_out);
static DWORD WINAPI HookMsgWaitExDbg(DWORD count, const HANDLE *handles,
                                     DWORD wake_mask, DWORD timeout, DWORD options);
static DWORD WINAPI HookMsgWaitDbg(DWORD count, const HANDLE *handles, BOOL wait_all,
                                   DWORD wake_mask, DWORD timeout);
static void InstallDinputHooks(void);

static void InstallWaitAndExitThreadHooks(void)
{
    HMODULE k = GetModuleHandleA("kernel32.dll");
    void *t;

    if (!k) return;
    t = MakeTrampolineVar((void *)GetProcAddress(k, "WaitForSingleObject"));
    if (t) {
        g_realWaitSingleDbg = (pfnWaitForSingleObjectDbg)t;
        PatchExport(k, "WaitForSingleObject", (void *)HookWaitForSingleObjectDbg);
    }
    t = MakeTrampolineVar((void *)GetProcAddress(k, "WaitForMultipleObjects"));
    if (t) {
        g_realWaitMultiDbg = (pfnWaitForMultipleObjectsDbg)t;
        PatchExport(k, "WaitForMultipleObjects", (void *)HookWaitForMultipleObjectsDbg);
    }
    t = MakeTrampolineVar((void *)GetProcAddress(k, "WaitForMultipleObjectsEx"));
    if (t) {
        g_realWaitMultiExDbg = (pfnWaitForMultipleObjectsExDbg)t;
        PatchExport(k, "WaitForMultipleObjectsEx", (void *)HookWaitForMultipleObjectsExDbg);
    }
    t = MakeTrampolineVar((void *)GetProcAddress(k, "FreeLibraryAndExitThread"));
    if (t)
        PatchExport(k, "FreeLibraryAndExitThread", (void *)HookFreeLibraryAndExitThread);
    t = MakeTrampolineVar((void *)GetProcAddress(k, "CreateThread"));
    if (t) {
        g_realCreateThreadDbg = (pfnCreateThreadDbg)t;
        PatchExport(k, "CreateThread", (void *)HookCreateThreadDbg);
    }
    {
        HMODULE u = GetModuleHandleA("user32.dll");

        if (u) {
            t = MakeTrampolineVar((void *)GetProcAddress(u, "MsgWaitForMultipleObjectsEx"));
            if (t) {
                g_realMsgWaitExDbg = (pfnMsgWaitExDbg)t;
                PatchExport(u, "MsgWaitForMultipleObjectsEx", (void *)HookMsgWaitExDbg);
            }
            t = MakeTrampolineVar((void *)GetProcAddress(u, "MsgWaitForMultipleObjects"));
            if (t) {
                g_realMsgWaitDbg = (pfnMsgWaitDbg)t;
                PatchExport(u, "MsgWaitForMultipleObjects", (void *)HookMsgWaitDbg);
            }
        }
    }
    InstallDinputHooks();
}

/* pfnMsgWait*Dbg typedefs/statics are declared above
 * InstallWaitAndExitThreadHooks (single definitions). */

static DWORD WINAPI HookMsgWaitExDbg(DWORD count, const HANDLE *handles,
                                     DWORD wake_mask, DWORD timeout, DWORD options)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    unsigned logged;

    if (!g_di_pump_tid && InClientImage(caller)) {
        char line[160];
        char *p = line;
        g_di_pump_tid = GetCurrentThreadId();
        p = Put(p, "AYODANCE_SHIM  DI pump tid=");
        p = PutHex(p, g_di_pump_tid);
        p = Put(p, " learned at MsgWaitForMultipleObjectsEx\n");
        *p = 0;
        LogRaw(line);
    }
    logged = MsgWaitGate(caller);
    DWORD r;

    if (logged) {
        char extra[96];
        char *q = extra;
        q = Put(q, "n=");
        q = PutHex(q, count);
        q = Put(q, " wake=");
        q = PutHex(q, wake_mask);
        q = Put(q, " timeout=");
        q = PutHex(q, timeout);
        q = Put(q, " opts=");
        q = PutHex(q, options);
        *q = 0;
        LogWaitEnter("MsgWaitForMultipleObjectsEx", caller, extra, logged);
    }
    r = g_realMsgWaitExDbg
            ? g_realMsgWaitExDbg(count, handles, wake_mask, timeout, options)
            : 0xFFFFFFFFu;
    if (logged) {
        char line[128];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  MsgWaitForMultipleObjectsEx EXIT r=");
        p = PutHex(p, r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    DiMainthreadFocusCheck();
    return r;
}

static DWORD WINAPI HookMsgWaitDbg(DWORD count, const HANDLE *handles, BOOL wait_all,
                                   DWORD wake_mask, DWORD timeout)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    unsigned logged = MsgWaitGate(caller);
    DWORD r;

    if (logged) {
        char extra[96];
        char *q = extra;
        q = Put(q, "n=");
        q = PutHex(q, count);
        q = Put(q, " timeout=");
        q = PutHex(q, timeout);
        *q = 0;
        LogWaitEnter("MsgWaitForMultipleObjects", caller, extra, logged);
    }
    r = g_realMsgWaitDbg
            ? g_realMsgWaitDbg(count, handles, wait_all, wake_mask, timeout)
            : 0xFFFFFFFFu;
    if (logged) {
        char line[128];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  MsgWaitForMultipleObjects EXIT r=");
        p = PutHex(p, r);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return r;
}

/* pfnCreateThreadDbg typedef/static declared above
 * InstallWaitAndExitThreadHooks (single definitions). */
static unsigned g_create_thread_log_count;

static HANDLE WINAPI HookCreateThreadDbg(const void *attr, SIZE_T stack_size,
                                         const void *start, void *param,
                                         DWORD flags, DWORD *tid_out)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    HANDLE r = g_realCreateThreadDbg
                   ? g_realCreateThreadDbg(attr, stack_size, start, param, flags, tid_out)
                   : NULL;

    if ((InClientImage(caller) || WaitLogWorthy(caller)) &&
        g_create_thread_log_count < 200) {
        char line[224];
        char *p = line;
        g_create_thread_log_count++;
        p = Put(p, "AYODANCE_SHIM  CreateThread start=");
        p = PutHex(p, (DWORD)(ULONG_PTR)start);
        p = Put(p, " caller=");
        p = PutHex(p, caller);
        p = Put(p, " tid=");
        p = PutHex(p, GetCurrentThreadId());
        p = Put(p, " -> h=");
        p = PutHex(p, (DWORD)(ULONG_PTR)r);
        if (tid_out && !IsBadReadPtr(tid_out, 4)) {
            p = Put(p, " newtid=");
            p = PutHex(p, *tid_out);
        }
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
        LogPtrModule("ct-start", (DWORD)(ULONG_PTR)start);
    }
    return r;
}

/* ------------------------------------------------------- DI8 reacquire --
 * Focus loss unacquires DirectInput devices (exclusive fullscreen:
 * one alt-tab away/back permanently kills polled mouse+keyboard
 * while the dinput thread stays alive in MsgWait). The game never
 * reacquires. We vtable-hook CreateDevice/Acquire/Unacquire/
 * Release/SetCooperativeLevel on captured interfaces and run a
 * watcher that retries Acquire on captured devices until it
 * succeeds again. Slots (dinput.h, A/W identical):
 *   IDirectInput8:       CreateDevice=3
 *   IDirectInputDevice8: Release=2, Acquire=7, Unacquire=8,
 *                        SetCooperativeLevel=13 */
static BOOL DiReacquireEnabled(void)
{
    return EnvDefaultOn("AYODANCE_DI_REACQUIRE", "AYODANCE_NO_DI_REACQUIRE");
}

typedef long (WINAPI *pfnDiCreateDevice)(void *, const void *, void **, void *);
typedef long (WINAPI *pfnDiAcquire)(void *);
typedef unsigned long (WINAPI *pfnDiReleaseFn)(void *);
typedef long (WINAPI *pfnDiSetCoop)(void *, HWND, DWORD);

static DWORD g_mgr_vts[4][2];          /* vt, orig_create */
static DWORD g_dev_vts[8][6];          /* vt, acquire, unacquire, release, setcoop, getstate */
static unsigned g_dev_vt_next;
static DWORD g_di_devices[16][4];      /* iface, orig_acquire, orig_getstate, cbData */
/* g_di_game_hwnd is declared with the top forward declarations. */
static DWORD g_di_owner_tid;
/* g_di_pump_tid is declared with the top forward declarations. */
static DWORD g_di_reacquire_req;       /* 0=none, 1=focus-regain, 2=verified-lost */
static DWORD g_di_req_tick;
static DWORD g_di_flags[16][2];        /* iface, SetCooperativeLevel flags */
static BOOL g_di_devices_acquired[16];
static unsigned g_dev_next;
static BOOL g_di_watcher_started;
static unsigned g_di_log_count;

static DWORD VtableOf(void *iface)
{
    if (!iface || IsBadReadPtr(iface, 4)) return 0;
    return *(DWORD *)(ULONG_PTR)iface;
}

static DWORD VtablePatch(DWORD vt, unsigned slot, void *hook)
{
    DWORD *entry;
    DWORD orig, old;

    if (vt < 0x10000) return 0;
    entry = (DWORD *)(ULONG_PTR)(vt + slot * 4);
    if (IsBadReadPtr(entry, 4)) return 0;
    orig = *entry;
    if (orig == (DWORD)(ULONG_PTR)hook) return orig;
    if (!VirtualProtect(entry, 4, PAGE_READWRITE, &old)) return 0;
    *entry = (DWORD)(ULONG_PTR)hook;
    VirtualProtect(entry, 4, old, &old);
    return orig;
}

static char *PutGuid(char *p, const void *guid)
{
    static const char hd[] = "0123456789ABCDEF";
    const unsigned char *b = (const unsigned char *)guid;
    unsigned i;

    p = Put(p, " guid=");
    if (!guid || IsBadReadPtr(guid, 16)) {
        p = Put(p, "bad");
        return p;
    }
    for (i = 0; i < 16; i++) {
        *p++ = hd[(b[i] >> 4) & 0xF];
        *p++ = hd[b[i] & 0xF];
    }
    return p;
}

static void DiLog(const char *line)
{
    if (g_di_log_count++ < 400) LogRaw(line);
}

static BOOL DevVtLookup(DWORD vt, DWORD out5[5])
{
    unsigned i;

    if (!vt) return FALSE;
    for (i = 0; i < 8; i++) {
        if (g_dev_vts[i][0] == vt) {
            out5[0] = g_dev_vts[i][1];
            out5[1] = g_dev_vts[i][2];
            out5[2] = g_dev_vts[i][3];
            out5[3] = g_dev_vts[i][4];
            out5[4] = g_dev_vts[i][5];
            return TRUE;
        }
    }
    return FALSE;
}

static long WINAPI HookDiAcquire(void *thisp)
{
    DWORD vt = VtableOf(thisp);
    DWORD rec[5];
    pfnDiAcquire orig;
    long r;
    unsigned i;

    if (!DevVtLookup(vt, rec) || !rec[0]) return (long)0x8007000Eu;
    orig = (pfnDiAcquire)(ULONG_PTR)rec[0];
    r = orig(thisp);
    for (i = 0; i < 16; i++)
        if (g_di_devices[i][0] == (DWORD)(ULONG_PTR)thisp)
            g_di_devices_acquired[i] = r >= 0;
    {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI Acquire dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)thisp);
        p = Put(p, " hr=");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        DiLog(line);
    }
    return r;
}

static long WINAPI HookDiUnacquire(void *thisp)
{
    DWORD vt = VtableOf(thisp);
    DWORD rec[5];
    pfnDiAcquire orig;
    long r;
    unsigned i;

    if (!DevVtLookup(vt, rec) || !rec[1]) return (long)0x8007000Eu;
    orig = (pfnDiAcquire)(ULONG_PTR)rec[1];
    r = orig(thisp);
    /* Reset-unpin trigger: release-path Unacquire callers (never the
     * per-frame loss-loop callers 0x009C5DB7/0x009C5DC2) open the
     * window; the cushion refs are taken in ResetUnpinOpen. */
    if (PinMode() == 3) {
        DWORD uc = (DWORD)(ULONG_PTR)__builtin_return_address(0);
        if (uc == 0x009C5AF0 || uc == 0x009C5B06) ResetUnpinOpen(uc);
    }
    /* Log only real transitions: the game calls Unacquire per
     * frame while a device is lost (hundreds of S_FALSE calls). */
    {
        BOOL was = FALSE;
        for (i = 0; i < 16; i++) {
            if (g_di_devices[i][0] == (DWORD)(ULONG_PTR)thisp) {
                was = g_di_devices_acquired[i];
                g_di_devices_acquired[i] = FALSE;
            }
        }
        if (!was) return r;
    }
    {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI Unacquire dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)thisp);
        p = Put(p, " hr=");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        DiLog(line);
    }
    return r;
}

static unsigned long WINAPI HookDiRelease(void *thisp)
{
    DWORD vt = VtableOf(thisp);
    DWORD rec[5];
    pfnDiReleaseFn orig;
    unsigned i;

    /* Clear the capture BEFORE the real Release can free the
     * object, so the watcher never calls into freed memory. */
    for (i = 0; i < 16; i++) {
        if (g_di_devices[i][0] == (DWORD)(ULONG_PTR)thisp) {
            g_di_devices[i][0] = 0;
            g_di_devices[i][1] = 0;
            g_di_devices[i][2] = 0;
            g_di_devices[i][3] = 0;
            g_di_devices_acquired[i] = FALSE;
        }
    }
    if (!DevVtLookup(vt, rec) || !rec[2]) return 0;
    orig = (pfnDiReleaseFn)(ULONG_PTR)rec[2];
    return orig(thisp);
}

typedef long (WINAPI *pfnDiGetState)(void *, DWORD, void *);

static long WINAPI HookDiGetState(void *thisp, DWORD cb, void *buf)
{
    DWORD vt = VtableOf(thisp);
    DWORD rec[5];
    pfnDiGetState orig;
    long r;

    if (!DevVtLookup(vt, rec) || !rec[4]) return (long)0x8007000Eu;
    orig = (pfnDiGetState)(ULONG_PTR)rec[4];
    r = orig(thisp, cb, buf);
    if (r < 0) {
        char line[192];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI GetDeviceState dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)thisp);
        p = Put(p, " cb=");
        p = PutHex(p, cb);
        p = Put(p, " hr=");
        p = PutHex(p, (DWORD)r);
        p = Put(p, " caller=");
        p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
        *p++ = '\n';
        *p = 0;
        DiLog(line);
    }
    return r;
}

/* user32 entry points used by the reacquire machinery, resolved
 * at runtime (this build links kernel32 only). */
typedef HWND (WINAPI *pfnGetForegroundWindowDbg)(void);
typedef BOOL (WINAPI *pfnSetForegroundWindowDbg)(HWND);
typedef BOOL (WINAPI *pfnPostMessageADbg)(HWND, UINT, WPARAM, LPARAM);

static HWND DiGetForegroundWindow(void)
{
    static pfnGetForegroundWindowDbg f;
    if (!f) {
        HMODULE u = GetModuleHandleA("user32.dll");
        if (u) f = (pfnGetForegroundWindowDbg)(ULONG_PTR)GetProcAddress(u, "GetForegroundWindow");
    }
    return f ? f() : NULL;
}

static BOOL DiSetForegroundWindow(HWND hwnd)
{
    static pfnSetForegroundWindowDbg f;
    if (!f) {
        HMODULE u = GetModuleHandleA("user32.dll");
        if (u) f = (pfnSetForegroundWindowDbg)(ULONG_PTR)GetProcAddress(u, "SetForegroundWindow");
    }
    return f ? f(hwnd) : FALSE;
}

static BOOL DiPostMessageA(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static pfnPostMessageADbg f;
    if (!f) {
        HMODULE u = GetModuleHandleA("user32.dll");
        if (u) f = (pfnPostMessageADbg)(ULONG_PTR)GetProcAddress(u, "PostMessageA");
    }
    return f ? f(hwnd, msg, wp, lp) : FALSE;
}

/* v4/v5: full reacquire cycle run ON THE GAME MAIN THREAD (from
 * the GetMessageW/PeekMessageW/MsgWait hooks): Unacquire ->
 * SetCooperativeLevel(saved hwnd/flags) -> Acquire -> verify via
 * GetDeviceState with the exact per-device cbData. Background-
 * thread Acquire returned success in v3 yet input stayed dead;
 * the backend apparently only (re)registers delivery when the
 * owning thread drives it. */
static DWORD DiFlagsFor(DWORD iface)
{
    unsigned i;

    for (i = 0; i < 16; i++)
        if (g_di_flags[i][0] == iface) return g_di_flags[i][1];
    return 0;
}

static void DiMainthreadCycle(const char *reason)
{
    DWORD gh = g_di_game_hwnd;
    unsigned i;

    for (i = 0; i < 16; i++) {
        DWORD iface = g_di_devices[i][0];
        DWORD orig_acq = g_di_devices[i][1];
        DWORD orig_gs = g_di_devices[i][2];
        DWORD cb = g_di_devices[i][3];
        DWORD vt, rec[5];
        long hr_u = 0, hr_coop = -1, hr_a, hr_state = 0;
        DWORD flags;

        if (!iface || !orig_acq) continue;
        vt = VtableOf((void *)(ULONG_PTR)iface);
        if (!DevVtLookup(vt, rec)) continue;
        if (rec[1])
            hr_u = ((pfnDiAcquire)(ULONG_PTR)rec[1])((void *)(ULONG_PTR)iface);
        flags = DiFlagsFor(iface);
        if (flags && rec[3])
            hr_coop = ((pfnDiSetCoop)(ULONG_PTR)rec[3])(
                (void *)(ULONG_PTR)iface, (HWND)(ULONG_PTR)gh, flags);
        hr_a = ((pfnDiAcquire)(ULONG_PTR)orig_acq)((void *)(ULONG_PTR)iface);
        if (orig_gs) {
            unsigned char buf[512];
            unsigned k;
            volatile unsigned char *vb = buf;
            for (k = 0; k < sizeof(buf); k++) vb[k] = 0;
            hr_state = ((pfnDiGetState)(ULONG_PTR)orig_gs)(
                (void *)(ULONG_PTR)iface, cb ? cb : 256, buf);
        }
        if (g_di_devices[i][0] == iface)
            g_di_devices_acquired[i] = hr_state >= 0;
        {
            char line[256];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  DI main-cycle dev=");
            p = PutHex(p, iface);
            p = Put(p, " reason=");
            p = Put(p, reason);
            p = Put(p, " unacq_hr=");
            p = PutHex(p, (DWORD)hr_u);
            p = Put(p, " setcoop_hr=");
            p = PutHex(p, (DWORD)hr_coop);
            p = Put(p, " acq_hr=");
            p = PutHex(p, (DWORD)hr_a);
            p = Put(p, " state_hr=");
            p = PutHex(p, (DWORD)hr_state);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
    }
    FlushLog();
}

/* Poll foreground state from the game main thread (called from
 * GetMessageW/PeekMessageW/MsgWaitForMultipleObjectsEx hooks,
 * throttled to 250ms). The watcher thread sets the
 * g_di_reacquire_req latch on focus regain / verified loss; any
 * accepted thread consumes it on its very next hook return. The
 * direct fg-transition path below remains as a second trigger. */
static void DiMainthreadFocusCheck(void)
{
    static DWORD last_poll;
    static BOOL was_focused = TRUE;
    static BOOL init;
    DWORD tid;
    BOOL tid_ok;
    DWORD req;

    if (!g_di_game_hwnd) return;
    tid = GetCurrentThreadId();
    tid_ok = (g_di_owner_tid && tid == g_di_owner_tid) ||
             (g_di_pump_tid && tid == g_di_pump_tid) ||
             (!g_di_owner_tid && !g_di_pump_tid);
    if (!tid_ok) return;
    req = g_di_reacquire_req;
    if (req) {
        char line[224];
        char *p = line;
        g_di_reacquire_req = 0;
        if (req == 1) {
            BOOL r1 = DiPostMessageA((HWND)(ULONG_PTR)g_di_game_hwnd, 0x1C, 1, 0);
            BOOL r2 = DiPostMessageA((HWND)(ULONG_PTR)g_di_game_hwnd, 0x06, 1, 0);
            p = Put(p, "AYODANCE_SHIM  DI synthetic activation posted (latch) actapp=");
            p = PutHex(p, (DWORD)r1);
            p = Put(p, " activate=");
            p = PutHex(p, (DWORD)r2);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
            FlushLog();
        }
        DiMainthreadCycle(req == 1 ? "latch-focus" : "latch-lost");
        return;
    }
    {
        DWORD now = GetTickCount();
        BOOL focused;

        if (now - last_poll < 250) return;
        last_poll = now;
        focused = (DWORD)(ULONG_PTR)DiGetForegroundWindow() == g_di_game_hwnd;
        if (!init) {
            was_focused = focused;
            init = TRUE;
            return;
        }
        if (focused && !was_focused) {
            char line[192];
            char *p = line;
            BOOL r1, r2;
            p = Put(p, "AYODANCE_SHIM  DI main focus regained gh=");
            p = PutHex(p, g_di_game_hwnd);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
            r1 = DiPostMessageA((HWND)(ULONG_PTR)g_di_game_hwnd, 0x1C, 1, 0);
            r2 = DiPostMessageA((HWND)(ULONG_PTR)g_di_game_hwnd, 0x06, 1, 0);
            p = line;
            p = Put(p, "AYODANCE_SHIM  DI synthetic activation posted actapp=");
            p = PutHex(p, (DWORD)r1);
            p = Put(p, " activate=");
            p = PutHex(p, (DWORD)r2);
            p = Put(p, " (WM_ACTIVATEAPP=1 WM_ACTIVATE=WA_ACTIVE)\n");
            *p = 0;
            LogRaw(line);
            FlushLog();
            DiMainthreadCycle("focus-regain");
        }
        was_focused = focused;
    }
}

static long WINAPI HookDiSetCoop(void *thisp, HWND hwnd, DWORD flags)
{
    DWORD vt = VtableOf(thisp);

    if (hwnd) g_di_game_hwnd = (DWORD)(ULONG_PTR)hwnd;
    if (!g_di_owner_tid) {
        char line[160];
        char *p = line;
        g_di_owner_tid = GetCurrentThreadId();
        p = Put(p, "AYODANCE_SHIM  DI owner tid=");
        p = PutHex(p, g_di_owner_tid);
        p = Put(p, " captured at SetCooperativeLevel\n");
        *p = 0;
        LogRaw(line);
    }
    {
        BOOL set = FALSE;
        unsigned i;
        for (i = 0; i < 16; i++) {
            if (g_di_flags[i][0] == (DWORD)(ULONG_PTR)thisp) {
                g_di_flags[i][1] = flags;
                set = TRUE;
                break;
            }
        }
        if (!set) {
            for (i = 0; i < 16; i++) {
                if (!g_di_flags[i][0]) {
                    g_di_flags[i][0] = (DWORD)(ULONG_PTR)thisp;
                    g_di_flags[i][1] = flags;
                    break;
                }
            }
        }
    }
    DWORD rec[5];
    pfnDiSetCoop orig;
    long r;

    if (!DevVtLookup(vt, rec) || !rec[3]) return (long)0x8007000Eu;
    orig = (pfnDiSetCoop)(ULONG_PTR)rec[3];
    r = orig(thisp, hwnd, flags);
    {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI SetCooperativeLevel dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)thisp);
        p = Put(p, " hwnd=");
        p = PutHex(p, (DWORD)(ULONG_PTR)hwnd);
        p = Put(p, " flags=");
        p = PutHex(p, flags);
        p = Put(p, " hr=");
        p = PutHex(p, (DWORD)r);
        *p++ = '\n';
        *p = 0;
        DiLog(line);
    }
    return r;
}

static DWORD WINAPI DiWatcherThread(LPVOID lp)
{
    /* v9: monitor + latch, NEVER Acquire from this thread.
     * Verify real state via GetDeviceState (slot 9) with the
     * EXACT per-device cbData and watch GetForegroundWindow vs
     * the SetCooperativeLevel hwnd. The latch is consumed only
     * on the game main thread (DiMainthreadFocusCheck in the
     * message hooks); the old >2s watcher fallback stole the
     * latch and its foreign-thread Acquire got E_ACCESSDENIED
     * (soaks #12/#14), so it is gone - past 8500ms we only warn. */
    BOOL was_focused = TRUE;
    BOOL focus_init = FALSE;
    BOOL wake_warned = FALSE;

    (void)lp;
    for (;;) {
        unsigned i;
        DWORD gh;
        BOOL focused;

        Sleep(500);
        if (g_di_reacquire_req) {
            if (!wake_warned &&
                GetTickCount() - g_di_req_tick > 8500) {
                wake_warned = TRUE;
                LogRaw("AYODANCE_SHIM  DI latch unconsumed after 8500ms (main thread not returning?)\n");
                FlushLog();
            }
        } else {
            wake_warned = FALSE;
        }
        gh = g_di_game_hwnd;
        focused = gh && (DWORD)(ULONG_PTR)DiGetForegroundWindow() == gh;
        if (!focus_init) {
            was_focused = focused;
            focus_init = TRUE;
        } else if (focused && !was_focused) {
            char line[128];
            char *p = line;
            BOOL sfr;
            p = Put(p, "AYODANCE_SHIM  DI focus regained gh=");
            p = PutHex(p, gh);
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
            FlushLog();
            sfr = DiSetForegroundWindow((HWND)(ULONG_PTR)gh);
            if (!g_di_reacquire_req) {
                g_di_reacquire_req = 1;
                g_di_req_tick = GetTickCount();
            }
            p = line;
            p = Put(p, "AYODANCE_SHIM  DI watcher SetForegroundWindow r=");
            p = PutHex(p, (DWORD)sfr);
            p = Put(p, " latch=1 (focus-regain)\n");
            *p = 0;
            LogRaw(line);
            FlushLog();
        } else if (!focused && was_focused && gh) {
            char line[128];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  DI focus lost fg=");
            p = PutHex(p, (DWORD)(ULONG_PTR)DiGetForegroundWindow());
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
        was_focused = focused;
        for (i = 0; i < 16; i++) {
            DWORD iface = g_di_devices[i][0];
            DWORD orig_gs = g_di_devices[i][2];
            DWORD cb = g_di_devices[i][3];
            long hr_state;

            if (!iface) continue;
            if (orig_gs) {
                unsigned char buf[512];
                unsigned k;
                volatile unsigned char *vb = buf;
                for (k = 0; k < sizeof(buf); k++) vb[k] = 0;
                hr_state = ((pfnDiGetState)(ULONG_PTR)orig_gs)(
                    (void *)(ULONG_PTR)iface, cb ? cb : 256, buf);
            } else {
                hr_state = 0;
            }
            if (g_di_devices[i][0] != iface) continue;
            if (hr_state >= 0) {
                if (!g_di_devices_acquired[i]) {
                    char line[160];
                    char *p = line;
                    g_di_devices_acquired[i] = TRUE;
                    p = Put(p, "AYODANCE_SHIM  DI verified-acquired dev=");
                    p = PutHex(p, iface);
                    p = Put(p, " hr=");
                    p = PutHex(p, (DWORD)hr_state);
                    *p++ = '\n';
                    *p = 0;
                    LogRaw(line);
                }
                continue;
            }
            /* Verified lost now (monitor-only: latch for the
             * main-thread hooks to run the cycle). */
            if (g_di_devices_acquired[i]) {
                char line[160];
                char *p = line;
                g_di_devices_acquired[i] = FALSE;
                p = Put(p, "AYODANCE_SHIM  DI verified-lost dev=");
                p = PutHex(p, iface);
                p = Put(p, " hr=");
                p = PutHex(p, (DWORD)hr_state);
                *p++ = '\n';
                *p = 0;
                LogRaw(line);
                if (!g_di_reacquire_req) {
                    g_di_reacquire_req = 2;
                    g_di_req_tick = GetTickCount();
                }
            }
        }
    }
}

static void StartDiWatcher(void)
{
    if (g_di_watcher_started || !DiReacquireEnabled()) return;
    g_di_watcher_started = TRUE;
    CreateThread(NULL, 0, DiWatcherThread, NULL, 0, NULL);
    LogRaw("AYODANCE_SHIM  DI reacquire watcher started\n");
}

static void HookDeviceVtable(void *dev)
{
    DWORD vt = VtableOf(dev);
    DWORD rec[5];
    DWORD oa, ou, orl, osc, og;
    unsigned i;

    if (!vt || DevVtLookup(vt, rec)) return;
    oa = VtablePatch(vt, 7, (void *)HookDiAcquire);
    ou = VtablePatch(vt, 8, (void *)HookDiUnacquire);
    orl = VtablePatch(vt, 2, (void *)HookDiRelease);
    osc = VtablePatch(vt, 13, (void *)HookDiSetCoop);
    og = VtablePatch(vt, 9, (void *)HookDiGetState);
    i = g_dev_vt_next++ % 8;
    g_dev_vts[i][0] = vt;
    g_dev_vts[i][1] = oa;
    g_dev_vts[i][2] = ou;
    g_dev_vts[i][3] = orl;
    g_dev_vts[i][4] = osc;
    g_dev_vts[i][5] = og;
    {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI device vtable hooked vt=");
        p = PutHex(p, vt);
        p = Put(p, " acquire=");
        p = PutHex(p, oa);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
}

static void RegisterDiDevice(void *dev, DWORD cb)
{
    DWORD vt = VtableOf(dev);
    DWORD rec[5];
    DWORD oa = 0, og = 0;
    unsigned i;

    if (DevVtLookup(vt, rec)) {
        oa = rec[0];
        og = rec[4];
    }
    for (i = 0; i < 16; i++) {
        if (g_di_devices[i][0] == (DWORD)(ULONG_PTR)dev) {
            g_di_devices[i][1] = oa;
            g_di_devices[i][2] = og;
            g_di_devices[i][3] = cb;
            return;
        }
    }
    for (i = 0; i < 16; i++) {
        if (!g_di_devices[i][0]) {
            g_di_devices[i][0] = (DWORD)(ULONG_PTR)dev;
            g_di_devices[i][1] = oa;
            g_di_devices[i][2] = og;
            g_di_devices[i][3] = cb;
            g_di_devices_acquired[i] = FALSE;
            StartDiWatcher();
            return;
        }
    }
    i = g_dev_next++ % 16;
    g_di_devices[i][0] = (DWORD)(ULONG_PTR)dev;
    g_di_devices[i][1] = oa;
    g_di_devices[i][2] = og;
    g_di_devices[i][3] = cb;
    g_di_devices_acquired[i] = FALSE;
    StartDiWatcher();
}

static long WINAPI HookDiCreateDevice(void *thisp, const void *rguid,
                                      void **out, void *unk)
{
    DWORD vt = VtableOf(thisp);
    DWORD orig = 0;
    pfnDiCreateDevice f;
    long r;
    unsigned i;

    for (i = 0; i < 4; i++)
        if (g_mgr_vts[i][0] && g_mgr_vts[i][0] == vt) orig = g_mgr_vts[i][1];
    if (!orig) return (long)0x8007000Eu;
    f = (pfnDiCreateDevice)(ULONG_PTR)orig;
    r = f(thisp, rguid, out, unk);
    {
        char line[256];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  DI CreateDevice mgr=");
        p = PutHex(p, (DWORD)(ULONG_PTR)thisp);
        p = Put(p, " hr=");
        p = PutHex(p, (DWORD)r);
        p = PutGuid(p, rguid);
        if (r >= 0 && out && !IsBadReadPtr(out, 4)) {
            p = Put(p, " dev=");
            p = PutHex(p, (DWORD)(ULONG_PTR)*out);
        }
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    if (r >= 0 && out && !IsBadReadPtr(out, 4) && *out) {
        /* GetDeviceState buffer size is exact-match in Wine:
         * SysMouse uses DIMOUSESTATE (16B), keyboard 256B. */
        DWORD cb = 256;
        if (rguid && !IsBadReadPtr(rguid, 4)) {
            DWORD g0 = *(const DWORD *)rguid;
            if (g0 == 0x6F1D2B60u || g0 == 0x6F1D2B80u || g0 == 0x6F1D2B81u)
                cb = 16;
        }
        HookDeviceVtable(*out);
        RegisterDiDevice(*out, cb);
    }
    return r;
}

typedef long (WINAPI *pfnDI8CreateDbg)(HINSTANCE, DWORD, const void *, void **, void *);
static pfnDI8CreateDbg g_realDI8CreateDbg;

static long WINAPI HookDI8CreateDbg(HINSTANCE inst, DWORD ver, const void *riid,
                                    void **out, void *unk)
{
    DWORD caller = (DWORD)(ULONG_PTR)__builtin_return_address(0);
    long r = g_realDI8CreateDbg ? g_realDI8CreateDbg(inst, ver, riid, out, unk)
                                : (long)0x8007000Eu;
    char line[224];
    char *p = line;

    p = Put(p, "AYODANCE_SHIM  DirectInput8Create caller=");
    p = PutHex(p, caller);
    p = Put(p, " tid=");
    p = PutHex(p, GetCurrentThreadId());
    p = Put(p, " hr=");
    p = PutHex(p, (DWORD)r);
    p = PutGuid(p, riid);
    if (out && !IsBadReadPtr(out, 4)) {
        p = Put(p, " ifc=");
        p = PutHex(p, (DWORD)(ULONG_PTR)*out);
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
    if (r >= 0 && out && !IsBadReadPtr(out, 4) && *out && DiReacquireEnabled()) {
        DWORD mvt = VtableOf(*out);
        BOOL known = FALSE;
        unsigned i;

        for (i = 0; i < 4; i++)
            if (g_mgr_vts[i][0] == mvt && mvt) known = TRUE;
        if (mvt && !known) {
            DWORD oc = VtablePatch(mvt, 3, (void *)HookDiCreateDevice);
            char l2[192];
            char *q = l2;
            for (i = 0; i < 4; i++) {
                if (!g_mgr_vts[i][0]) {
                    g_mgr_vts[i][0] = mvt;
                    g_mgr_vts[i][1] = oc;
                    break;
                }
            }
            q = Put(q, "AYODANCE_SHIM  DI manager vtable hooked vt=");
            q = PutHex(q, mvt);
            q = Put(q, " createorig=");
            q = PutHex(q, oc);
            *q++ = '\n';
            *q = 0;
            LogRaw(l2);
        }
    }
    return r;
}

static void InstallDinputHooks(void)
{
    static BOOL done;
    HMODULE d;
    void *t;

    if (done) return;
    d = GetModuleHandleA("dinput8.dll");
    if (!d) return;
    done = TRUE;
    t = MakeTrampolineVar((void *)GetProcAddress(d, "DirectInput8Create"));
    if (t) {
        g_realDI8CreateDbg = (pfnDI8CreateDbg)t;
        PatchExport(d, "DirectInput8Create", (void *)HookDI8CreateDbg);
    }
}

static BOOL CStrEqI(const char *s, const char *target)
{
    unsigned i;

    for (i = 0; i < 520; i++) {
        char a = s[i];
        char b = target[i];
        char al = (a >= 'A' && a <= 'Z') ? (char)(a + 32) : a;
        if (al != b) return FALSE;
        if (!a) return TRUE;
    }
    return FALSE;
}

static BOOL IatDiagAllowed(DWORD base)
{
    static DWORD table[8][2];
    static unsigned next;
    unsigned i;

    for (i = 0; i < 8; i++) {
        if (table[i][0] == base) {
            table[i][1]++;
            return table[i][1] <= 2;
        }
    }
    i = next++ % 8;
    table[i][0] = base;
    table[i][1] = 1;
    return TRUE;
}

static unsigned IatPatchModule(DWORD base, const char *label)
{
    BOOL diag = IatDiagAllowed(base);
    LONG e_lfanew;
    DWORD nt, opt, dd, imp_rva, desc, patched = 0, dn = 0, iter;

    if (base < 0x10000 || IsBadReadPtr((void *)(ULONG_PTR)base, 0x40)) {
        if (diag) LogRaw("AYODANCE_SHIM  IAT scan: base unreadable\n");
        return 0;
    }
    if (*(WORD *)(ULONG_PTR)base != 0x5A4D) return 0;
    e_lfanew = *(LONG *)(ULONG_PTR)(base + 0x3C);
    if (e_lfanew <= 0 || e_lfanew > 0x1000) return 0;
    nt = base + (DWORD)e_lfanew;
    if (*(DWORD *)(ULONG_PTR)nt != 0x00004550u) return 0;
    opt = nt + 24;
    if (*(WORD *)(ULONG_PTR)opt == 0x10B) dd = opt + 96;
    else if (*(WORD *)(ULONG_PTR)opt == 0x20B) dd = opt + 112;
    else return 0;
    imp_rva = *(DWORD *)(ULONG_PTR)(dd + 8);
    if (diag) {
        char line[224];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  IAT scan ");
        p = Put(p, label);
        p = Put(p, " base=");
        p = PutHex(p, base);
        p = Put(p, " magic=");
        p = PutHex(p, *(WORD *)(ULONG_PTR)opt);
        p = Put(p, " imp_rva=");
        p = PutHex(p, imp_rva);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    if (!imp_rva) return 0;
    desc = base + imp_rva;
    for (iter = 0; iter < 256; iter++) {
        DWORD oft = *(DWORD *)(ULONG_PTR)desc;
        DWORD ft = *(DWORD *)(ULONG_PTR)(desc + 12);
        DWORD name_rva = *(DWORD *)(ULONG_PTR)(desc + 16);
        const char *dllname;
        BOOL is_k32, is_ntdll;
        DWORD int_base, iat_base, j;

        desc += 20;
        if (!oft && !ft && !name_rva) break;
        if (!name_rva || !ft) continue;
        dllname = (const char *)(ULONG_PTR)(base + name_rva);
        if (IsBadReadPtr(dllname, 8)) continue;
        if (diag && dn < 5) {
            char line[128];
            char *p = line;
            unsigned k;
            dn++;
            p = Put(p, "AYODANCE_SHIM  IAT desc dll=");
            for (k = 0; k < 48 && dllname[k]; k++) *p++ = dllname[k];
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
        is_k32 = CStrEqI(dllname, "kernel32.dll");
        is_ntdll = CStrEqI(dllname, "ntdll.dll");
        if (!is_k32 && !is_ntdll) continue;
        int_base = base + (oft ? oft : ft);
        iat_base = base + ft;
        for (j = 0; j <= 4096; j++) {
            DWORD orig = *(DWORD *)(ULONG_PTR)(int_base + j * 4);
            DWORD slot, was, old, hook;
            const char *fname;
            unsigned kind;

            if (!orig) break;
            slot = iat_base + j * 4;
            if (orig & 0x80000000u) continue;
            fname = (const char *)(ULONG_PTR)(base + orig + 2);
            if (IsBadReadPtr(fname, 8)) continue;
            if (is_k32 && CStrEqI(fname, "ExitProcess")) {
                hook = (DWORD)(ULONG_PTR)HookExitProcess;
                kind = 0;
            } else if (is_k32 && CStrEqI(fname, "TerminateProcess")) {
                hook = (DWORD)(ULONG_PTR)HookTerminateProcess;
                kind = 1;
            } else if (is_ntdll && CStrEqI(fname, "RtlExitUserProcess")) {
                hook = (DWORD)(ULONG_PTR)HookRtlExitUserProcess;
                kind = 2;
            } else {
                continue;
            }
            was = *(DWORD *)(ULONG_PTR)slot;
            if (was == hook) continue;
            if (!VirtualProtect((void *)(ULONG_PTR)slot, 4, PAGE_READWRITE, &old))
                continue;
            *(DWORD *)(ULONG_PTR)slot = hook;
            VirtualProtect((void *)(ULONG_PTR)slot, 4, old, &old);
            if (kind == 1 && !g_realIatTerm)
                g_realIatTerm = (pfnTerminateProcess)(ULONG_PTR)was;
            if (kind == 2 && !g_realIatRtlExit)
                g_realIatRtlExit = (pfnRtlExitUserProcess)(ULONG_PTR)was;
            {
                char line[224];
                char *p = line;
                p = Put(p, "AYODANCE_SHIM  IAT patched ");
                p = Put(p, is_k32 ? "kernel32" : "ntdll");
                p = Put(p, "!");
                if (kind == 0) p = Put(p, "ExitProcess");
                else if (kind == 1) p = Put(p, "TerminateProcess");
                else p = Put(p, "RtlExitUserProcess");
                p = Put(p, " in ");
                p = Put(p, label);
                p = Put(p, " slot=");
                p = PutHex(p, slot);
                p = Put(p, " was=");
                p = PutHex(p, was);
                *p++ = '\n';
                *p = 0;
                LogRaw(line);
            }
            patched++;
        }
    }
    if (diag) {
        char line[160];
        char *p = line;
        p = Put(p, "AYODANCE_SHIM  IAT scan ");
        p = Put(p, label);
        p = Put(p, " patched=");
        p = PutHex(p, patched);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return patched;
}

/* Patch exit-function IAT slots in the main exe, kernel32, and
 * msvcrt (when loaded). Idempotent; safe to re-call from poll
 * loops and the heartbeat path in case Themida's unpack rewrites
 * the IAT after our first pass. */
static void InstallExitIatHooks(void)
{
    HMODULE exe = GetModuleHandleA(NULL);
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    HMODULE msvcrt = GetModuleHandleA("msvcrt.dll");

    if (exe) IatPatchModule((DWORD)(ULONG_PTR)exe, "Audition.exe");
    if (k32) IatPatchModule((DWORD)(ULONG_PTR)k32, "kernel32.dll");
    if (msvcrt) IatPatchModule((DWORD)(ULONG_PTR)msvcrt, "msvcrt.dll");
}

/*
 * MessageBox interceptors.  They log the exact text (so the failure can be
 * read from the log instead of a screenshot) and return IDOK, which lets a run
 * proceed unattended past modal error dialogs.
 */
/* MessageBoxA is entered by a jmp, so the caller's frame is still intact and
 * the return address sits at [esp].  A C function cannot see where the
 * compiler parked its parameters, so a two-instruction stub records the real
 * stack pointer first, then runs the C hook and pops the four stdcall args. */
extern "C" { DWORD g_box_rsp = 0; }
extern "C" int MsgBoxAC(HWND, LPCSTR, LPCSTR, UINT);
extern "C" void MsgBoxAThunk(void);

__asm__(
    ".text\n"
    ".globl _MsgBoxAThunk\n"
    "_MsgBoxAThunk:\n"
    "    movl %esp, _g_box_rsp\n"
    "    call _MsgBoxAC\n"
    "    ret $16\n"
);

extern "C" int MsgBoxAC(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type)
{
    char line[512];
    char *p = line;
    DWORD last_error = GetLastError();

    (void)type;
    {
        /* capture before anything else touches the error slot */
    }

    p = Put(p, "AYODANCE_SHIM  MessageBoxA title=");
    if (caption) while (*caption && p < line + 200) *p++ = *caption++;
    p = Put(p, " text=");
    if (text) while (*text && p < line + sizeof(line) - 4) *p++ = *text++;
    *p++ = '\n';
    *p = 0;
    OutputDebugStringA(line);
    {
        DWORD caller = *(DWORD *)(ULONG_PTR)g_box_rsp;
        char c[64];
        char *q = c;
        q = Put(q, "AYODANCE_SHIM  msgboxA caller=");
        q = PutHex(q, caller);
        *q++ = '\n';
        *q = 0;
        OutputDebugStringA(c);
        LogBytes("msgboxA-code", caller - 0x30, 0x90);
        LogGameFrames("game-frames");
        LogBytes("str-fmt", 0x0115c8e8, 64);
        LogBytes("str-txt", 0x0115c9b0, 64);
        LogBytes("str-b10", 0x0115cb10, 64);
        LogDword("xigncode-init-result", 0x03D02510);
        LogDword("g64-sysenter-ptr", 0x03C4EC64);
        DumpBoxSites(caller);
        {
            char e[96];
            char *q = e;
            q = Put(q, "AYODANCE_SHIM  GetLastError at box=");
            q = PutHex(q, last_error);
            *q++ = '\n';
            *q = 0;
            LogRaw(e);
        }
        StartWindowWatch();
        RedirectBoxReturn((DWORD)(ULONG_PTR)g_box_rsp, caller);
    }
    WatchCell("msgboxA");
    return 1;
}

static int WINAPI HookMessageBoxW(HWND hwnd, LPCWSTR text, LPCWSTR caption, UINT type)
{
    char line[512];
    char *p = line;

    (void)hwnd; (void)type;

    p = Put(p, "AYODANCE_SHIM  MessageBoxW title=");
    if (caption) while (*caption && p < line + 200) *p++ = (char)*caption++;
    p = Put(p, " text=");
    if (text) while (*text && p < line + sizeof(line) - 4) *p++ = (char)*text++;
    *p++ = '\n';
    *p = 0;
    OutputDebugStringA(line);
    WatchCell("msgboxW");
    return 1;
}

/* Overwrite the first bytes of an exported function with a jmp to ours. */
static void PatchExport(HMODULE module, const char *name, void *replacement)
{
    void *target;
    unsigned char *code;
    DWORD old;
    DWORD rel;

    if (!module) return;
    target = (void *)GetProcAddress(module, name);
    if (!target) return;

    code = (unsigned char *)target;
    rel = (DWORD)replacement - (DWORD)target - 5;

    VirtualProtect(target, 16, PAGE_EXECUTE_READWRITE, &old);
    code[0] = 0xE9;
    code[1] = (unsigned char)(rel);
    code[2] = (unsigned char)(rel >> 8);
    code[3] = (unsigned char)(rel >> 16);
    code[4] = (unsigned char)(rel >> 24);
    VirtualProtect(target, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 16);
    OutputDebugStringA("AYODANCE_SHIM  export hook installed\n");
}

static char *PutHex(char *p, DWORD v)
{
    static const char d[] = "0123456789ABCDEF";
    int i;
    for (i = 28; i >= 0; i -= 4)
        *p++ = d[(v >> i) & 0xF];
    return p;
}

static char *Put(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}

static void LogFrames(PVOID *frames, USHORT count)
{
    char line[160];
    USHORT i;

    for (i = 0; i < count; i++) {
        char *p = line;
        char name[MAX_PATH];
        HMODULE mod = NULL;
        const char *base = NULL;

        p = Put(p, "AYODANCE_SHIM  [");
        *p++ = (char)('0' + (i / 10));
        *p++ = (char)('0' + (i % 10));
        p = Put(p, "] ");
        p = PutHex(p, (DWORD)(ULONG_PTR)frames[i]);
        *p++ = ' ';

        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                               | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)frames[i], &mod) && mod) {
            if (GetModuleFileNameA(mod, name, MAX_PATH)) {
                const char *s = name;
                for (const char *q = name; *q; q++) if (*q == '\\') s = q + 1;
                base = s;
            }
        }

        if (base) {
            const char *s = base;
            while (*s) *p++ = *s++;
        } else {
            p = Put(p, "?");
        }

        *p++ = '\n';
        *p = 0;
        OutputDebugStringA(line);
    }
}




/* Diagnostic: watch the d3d9_device.device_parent.ops cell the crash bit us on. */
#define WATCH_ADDR 0x10CCF800u

static void WatchCell(const char *when)
{
    char line[160];
    char *p = line;
    DWORD v;

    if (IsBadReadPtr((LPVOID)(ULONG_PTR)WATCH_ADDR, 16)) return;
    v = *(DWORD *)(ULONG_PTR)WATCH_ADDR;
    p = Put(p, "AYODANCE_SHIM  watch[");
    p = Put(p, when);
    p = Put(p, "] ops=");
    p = PutHex(p, v);
    p = Put(p, " dev_parent+4=");
    p = PutHex(p, *(DWORD *)(ULONG_PTR)(WATCH_ADDR + 4));
    *p++ = '\n';
    *p = 0;
    OutputDebugStringA(line);
}


/*
 * Locate &d3d9_wined3d_device_parent_ops at runtime.
 *
 * d3d9_device_create() emits `mov DWORD PTR [reg+8], imm32` for
 *     device->device_parent.ops = &d3d9_wined3d_device_parent_ops;
 * where imm32 points at a table of four function pointers that all live in
 * d3d9's .text.  No other store in the module has that shape.
 */
static DWORD FindDeviceParentOps(void)
{
    static DWORD cached;
    unsigned char *base = (unsigned char *)GetModuleHandleA("d3d9.dll");
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *sec;
    unsigned char *tlo = 0, *thi = 0, *rlo = 0, *rhi = 0;
    unsigned char *p;
    unsigned int i, nsec;

    if (cached) return cached;
    if (!base || IsBadReadPtr(base, sizeof(IMAGE_DOS_HEADER))) return 0;
    dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (IsBadReadPtr(nt, sizeof(IMAGE_NT_HEADERS)) || nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    nsec = nt->FileHeader.NumberOfSections;
    sec = IMAGE_FIRST_SECTION(nt);
    for (i = 0; i < nsec; i++)
    {
        unsigned char *s = base + sec[i].VirtualAddress;
        if (!memcmp(sec[i].Name, ".text", 5)) { tlo = s; thi = s + sec[i].Misc.VirtualSize; }
        if (!memcmp(sec[i].Name, ".rdata", 6)) { rlo = s; rhi = s + sec[i].Misc.VirtualSize; }
    }
    if (!tlo || !rlo || IsBadReadPtr(tlo, thi - tlo)) return 0;

    for (p = tlo; p + 8 < thi; p++)
    {
        DWORD imm, *t;
        int k;

        if (p[0] != 0xC7 || (p[1] & 0xC0) != 0x40 || p[2] != 0x08) continue;
        imm = *(DWORD *)(p + 3);
        if (imm < (DWORD)(ULONG_PTR)rlo || imm + 16 > (DWORD)(ULONG_PTR)rhi) continue;

        t = (DWORD *)(ULONG_PTR)imm;
        for (k = 0; k < 4; k++)
            if (t[k] < (DWORD)(ULONG_PTR)tlo || t[k] >= (DWORD)(ULONG_PTR)thi) break;
        if (k != 4) continue;

        cached = imm;
        return imm;
    }
    return 0;
}

static void LogArgsAt(PCONTEXT ctx)
{
    char line[240];
    char *p = line;
    int i;

    if (IsBadReadPtr((LPVOID)(ULONG_PTR)ctx->Ebp, 0x40)) return;
    p = Put(p, "AYODANCE_SHIM  args ebp+8..");
    for (i = 2; i < 14; i++) {
        *p++ = ' ';
        p = PutHex(p, ((DWORD *)(ULONG_PTR)ctx->Ebp)[i]);
    }
    *p++ = '\n';
    *p = 0;
    OutputDebugStringA(line);
}

/* Does the object at 'base' hold 'value' in its first 0x90 bytes, and at what offset? */
static void FindIn(DWORD base, DWORD value, const char *tag)
{
    DWORD *w = (DWORD *)(ULONG_PTR)base;
    char line[128];
    char *p;
    int i;

    if (!base || IsBadReadPtr(w, 0x90)) return;
    for (i = 0; i < 0x90 / 4; i++) {
        if (w[i] == value) {
            p = line;
            p = Put(p, "AYODANCE_SHIM  ");
            p = Put(p, tag);
            *p++ = '+';
            p = PutHex(p, i * 4);
            p = Put(p, " == ");
            p = PutHex(p, value);
            *p++ = '\n';
            *p = 0;
            OutputDebugStringA(line);
        }
    }
}


static BOOL InWined3d(DWORD eip)
{
    static HMODULE w3d;
    HMODULE mod = NULL;

    if (!w3d) w3d = GetModuleHandleA("wined3d.dll");
    if (!w3d) return FALSE;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(ULONG_PTR)eip, &mod))
        return FALSE;
    return mod == w3d;
}

/* Commit a zero page so an access to genuinely uncommitted memory can be
 * retried instead of killing the process.  Bounded, and only for MEM_FREE. */
static unsigned g_zeroPages;

static BOOL CommitZeroPage(ULONG_PTR addr)
{
    MEMORY_BASIC_INFORMATION mbi;
    LPVOID page = (LPVOID)(addr & ~(ULONG_PTR)0xFFF);

    if (g_zeroPages >= 0) return FALSE; /* disabled: masked real faults */
    if (!VirtualQuery(page, &mbi, sizeof(mbi))) return FALSE;
    if (mbi.State != MEM_FREE) return FALSE;
    if (!VirtualAlloc(page, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) return FALSE;

    g_zeroPages++;
    OutputDebugStringA("AYODANCE_SHIM  committed zero page for uncommitted read\n");
    return TRUE;
}



/* Message boxes come from the client's own code, so scan the raw stack for
 * return addresses that land in Audition.exe's code range.  Crude but it shows
 * which init path raised the dialog without needing symbols. */
static void LogGameFrames(const char *tag)
{
    DWORD *sp = (DWORD *)__builtin_frame_address(0);
    char line[200];
    char *p = line;
    const DWORD lo = 0x401000, hi = 0x00d40000;
    unsigned i, printed = 0;

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, tag);
    for (i = 0; i < 96 && printed < 8; i++) {
        DWORD v;
        if (IsBadReadPtr(sp + i, 4)) break;
        v = sp[i];
        if (v < lo || v >= hi) continue;
        *p++ = ' ';
        p = PutHex(p, v);
        printed++;
    }
    *p++ = '\n';
    *p = 0;
    OutputDebugStringA(line);
}

/* Return addresses in the client image (Themida-unpacked ranges included).
 * Used on the exit path, where the interesting frames are all in Audition.exe. */
static void LogAuditionStack(const char *tag)
{
    DWORD *sp = (DWORD *)__builtin_frame_address(0);
    char line[320];
    char *p = line;
    unsigned i, printed = 0;
    const DWORD lo = 0x00400000, hi = 0x043f0000;

    p = Put(p, "AYODANCE_SHIM  ");
    p = Put(p, tag);
    for (i = 2; i < 96 && printed < 10; i++) {
        DWORD v;
        if (IsBadReadPtr(sp + i, 4)) break;
        v = sp[i];
        if (v < lo || v >= hi) continue;
        *p++ = ' ';
        p = PutHex(p, v);
        printed++;
    }
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

/* Dump 'len' bytes of live code/data, 16 per line, so a faulting or calling
 * site inside a hand-mapped module (XIGNCODE) can be disassembled afterwards. */
static void LogBytes(const char *tag, DWORD addr, unsigned len)
{
    const unsigned char *b = (const unsigned char *)(ULONG_PTR)addr;
    char line[160];
    unsigned off;

    if (IsBadReadPtr(b, len)) { OutputDebugStringA("AYODANCE_SHIM  code dump unreadable\n"); return; }
    for (off = 0; off < len; off += 16) {
        char *p = line;
        unsigned j;
        p = Put(p, "AYODANCE_SHIM  ");
        p = Put(p, tag);
        *p++ = '+';
        p = PutHex(p, off);
        *p++ = ':';
        for (j = 0; j < 16 && off + j < len; j++) {
            *p++ = ' ';
            *p++ = "0123456789ABCDEF"[(b[off + j] >> 4) & 0xF];
            *p++ = "0123456789ABCDEF"[b[off + j] & 0xF];
        }
        *p++ = '\n';
        *p = 0;
        OutputDebugStringA(line);
    }
}

static void LogHex(const char *tag, DWORD addr)
{
    const unsigned char *b = (const unsigned char *)(ULONG_PTR)addr;
    char line[128];
    int i;

    if (IsBadReadPtr(b, 48)) return;
    for (i = 0; i < 48; i += 16) {
        char *p = line;
        int j;
        p = Put(p, "AYODANCE_SHIM  ");
        p = Put(p, tag);
        *p++ = '+';
        p = PutHex(p, i);
        *p++ = ':';
        for (j = 0; j < 16; j++) {
            *p++ = ' ';
            *p++ = "0123456789ABCDEF"[(b[i + j] >> 4) & 0xF];
            *p++ = "0123456789ABCDEF"[b[i + j] & 0xF];
        }
        *p++ = '\n';
        *p = 0;
        OutputDebugStringA(line);
    }
}


/* One-line memory-map fact for an address: state, protect, region size. */
static void LogMem(const char *tag, DWORD addr)
{
    MEMORY_BASIC_INFORMATION mbi;
    char line[160];
    char *q = line;

    q = Put(q, "AYODANCE_SHIM  ");
    q = Put(q, tag);
    *q++ = '=';
    q = PutHex(q, addr);
    if (!VirtualQuery((LPVOID)(ULONG_PTR)(addr & ~(DWORD)0xFFF), &mbi, sizeof(mbi)))
    {
        q = Put(q, " query-failed\n");
        *q = 0;
        OutputDebugStringA(line);
        return;
    }
    q = Put(q, " state=");
    q = PutHex(q, (DWORD)mbi.State);
    q = Put(q, " prot=");
    q = PutHex(q, (DWORD)mbi.Protect);
    q = Put(q, " base=");
    q = PutHex(q, (DWORD)(ULONG_PTR)mbi.AllocationBase);
    q = Put(q, " rsize=");
    q = PutHex(q, (DWORD)mbi.RegionSize);
    *q++ = '\n';
    *q = 0;
    OutputDebugStringA(line);
}


/* wined3d_texture_decref faults on device->cs->thread_id when the client has
 * already destroyed the device (and released the command stream) but is still
 * releasing textures.  Nothing can be valid at that point: the texture belongs
 * to a dead device, so return 0 out of the function instead of tearing down. */
static BOOL RepairDeadTextureDecref(PCONTEXT ctx)
{
    static HMODULE w3d;
    const unsigned char *code = (const unsigned char *)(ULONG_PTR)ctx->Eip;
    MEMORY_BASIC_INFORMATION mbi;

    if (!w3d) w3d = GetModuleHandleA("wined3d.dll");
    if (!w3d) return FALSE;
    if ((DWORD)code < (DWORD)(ULONG_PTR)w3d || (DWORD)code >= (DWORD)(ULONG_PTR)w3d + 0x200000)
        return FALSE;
    if (IsBadReadPtr(code, 6)) return FALSE;
    /* mov ecx,[edx+0x1c80]   (cs->thread_id) */
    if (code[0] != 0x8B || code[1] != 0x8A || code[2] != 0x80 || code[3] != 0x1C)
        return FALSE;
    if (!VirtualQuery((LPVOID)(ULONG_PTR)(ctx->Edx & ~(DWORD)0xFFF), &mbi, sizeof(mbi)))
        return FALSE;
    if (mbi.State != MEM_FREE) return FALSE;

    {
        DWORD device = 0;

        if (!IsBadReadPtr((LPVOID)(ULONG_PTR)(ctx->Ebx + 0x10), 4))
            device = *(DWORD *)(ULONG_PTR)(ctx->Ebx + 0x10);
        return ResurrectDeadCs(ctx->Edx, device);
    }
}


/*
 * The client destroys a d3d9 device and only afterwards releases the textures
 * that belonged to it, so wined3d_texture_decref walks texture->resource.device
 * ->cs after the command stream has already been freed.  Windows tolerates the
 * ordering; wined3d does not.  Put a usable shell back at the same address:
 * zeroed pages (so thread_id == 0, i.e. "not the cs thread") whose first field
 * points at a do-nothing command-stream ops table.  Every path then enqueues
 * into a stub that returns scratch memory and never touches the dead GL
 * context.
 */
static void *ShimCsStub(void)
{
    static char scratch[0x400];
    return scratch;
}

static void *g_cs_ops[32];
static void *g_fake_state;

static BOOL ResurrectDeadCs(DWORD cs, DWORD device)
{
    LPVOID page;
    unsigned i;
    char line[96];
    char *q = line;

    if (!cs) return FALSE;
    page = VirtualAlloc((LPVOID)(ULONG_PTR)(cs & ~(DWORD)0xFFF), 0x2000,
                        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!page) return FALSE;
    if (!g_fake_state)
        g_fake_state = VirtualAlloc(NULL, 0x3000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    for (i = 0; i < sizeof(g_cs_ops) / sizeof(g_cs_ops[0]); i++)
        g_cs_ops[i] = (void *)ShimCsStub;
    /* struct wined3d_device_context: ops, device, state */
    *(DWORD *)(ULONG_PTR)cs = (DWORD)(ULONG_PTR)g_cs_ops;
    *(DWORD *)(ULONG_PTR)(cs + 4) = device;
    *(DWORD *)(ULONG_PTR)(cs + 8) = (DWORD)(ULONG_PTR)g_fake_state;

    q = Put(q, "AYODANCE_SHIM  resurrected dead cs at ");
    q = PutHex(q, cs);
    *q++ = '\n';
    *q = 0;
    OutputDebugStringA(line);
    return TRUE;
}

static void LogAccessViolation(PEXCEPTION_RECORD rec, PCONTEXT ctx)
{
    char line[128];
    char *p = line;
    PVOID frames[20];
    DWORD *frame;
    USHORT n = 0;

    p = Put(p, "AYODANCE_SHIM  AV eip=");
    p = PutHex(p, ctx->Eip);
    p = Put(p, " esp=");
    p = PutHex(p, ctx->Esp);
    if (rec->NumberParameters >= 2) {
        p = Put(p, rec->ExceptionInformation[0] ? " write=" : " read=");
        p = PutHex(p, (DWORD)rec->ExceptionInformation[1]);
    }
    *p++ = '\n';
    *p = 0;
    OutputDebugStringA(line);



    if (InWined3d((DWORD)ctx->Eip))
    {
        char line[128];
        char *q = line;
        DWORD tex = ctx->Ebx, dev = 0, cs = 0;

        LogHex("ebx", tex);
        if (!IsBadReadPtr((LPVOID)(ULONG_PTR)tex, 0x14))
        {
            dev = *(DWORD *)(ULONG_PTR)(tex + 0x10);
            LogHex("res.device", dev);
        }
        if (dev && !IsBadReadPtr((LPVOID)(ULONG_PTR)(dev + 0x12d0), 4))
        {
            cs = *(DWORD *)(ULONG_PTR)(dev + 0x12d0);
            q = line;
            q = Put(q, "AYODANCE_SHIM  dev=");
            q = PutHex(q, dev);
            q = Put(q, " dev.cs=");
            q = PutHex(q, cs);
            *q++ = '\n';
            *q = 0;
            OutputDebugStringA(line);
            if (cs && !IsBadReadPtr((LPVOID)(ULONG_PTR)(cs + 0x1c80), 4))
            {
                q = line;
                q = Put(q, "AYODANCE_SHIM  cs.thread_id=");
                q = PutHex(q, *(DWORD *)(ULONG_PTR)(cs + 0x1c80));
                *q++ = '\n';
                *q = 0;
                OutputDebugStringA(line);
            }
            else OutputDebugStringA("AYODANCE_SHIM  cs+0x1c80 unreadable\n");
            LogMem("cs", cs);
            LogMem("cs+0x1c80", cs + 0x1c80);
            LogMem("insn", ctx->Eip);
            if (!IsBadReadPtr((LPVOID)(ULONG_PTR)ctx->Eip, 12))
            {
                LogHex("eip", ctx->Eip);
            }
        }
    }
    {
        char r[160];
        char *q = r;
        q = Put(q, "AYODANCE_SHIM  regs eax="); q = PutHex(q, ctx->Eax);
        q = Put(q, " ebx="); q = PutHex(q, ctx->Ebx);
        q = Put(q, " ecx="); q = PutHex(q, ctx->Ecx);
        q = Put(q, " edx="); q = PutHex(q, ctx->Edx);
        q = Put(q, " esi="); q = PutHex(q, ctx->Esi);
        q = Put(q, " edi="); q = PutHex(q, ctx->Edi);
        q = Put(q, " ebp="); q = PutHex(q, ctx->Ebp);
        *q++ = '\n';
        *q = 0;
        OutputDebugStringA(r);
    }
    if (rec->NumberParameters >= 2 && (DWORD)rec->ExceptionInformation[1] < 0x10000)
    {
        DWORD dev;

        WatchCell("av");
        LogHex("ecx", ctx->Ecx);
        LogArgsAt(ctx);
        if (!IsBadReadPtr((LPVOID)(ULONG_PTR)ctx->Ebp, 0x24))
        {
            dev = ((DWORD *)(ULONG_PTR)ctx->Ebp)[7];   /* ebp+0x1C = device */
            LogHex("dev", dev);
            FindIn(dev, ctx->Ecx, "dev");
        }
    }

    frames[n++] = (PVOID)(ULONG_PTR)ctx->Eip;

    frame = (DWORD *)(ULONG_PTR)ctx->Ebp;
    while (n < 20 && frame && !((DWORD)frame & 3)) {
        DWORD next, ret;

        if (IsBadReadPtr(frame, 8)) break;
        next = frame[0];
        ret  = frame[1];
        if (!ret || ret < 0x10000) break;

        frames[n++] = (PVOID)(ULONG_PTR)ret;
        if (next <= (DWORD)frame) break;
        frame = (DWORD *)next;
    }

    LogFrames(frames, n);
}

/* True when the faulting instruction lives in kernel32/ntdll.
 * Faults there are usually deliberate SEH probes (IsBadReadPtr
 * and friends, ours or the game's): a VEH runs before SEH, so
 * repairing registers and continuing corrupts the probe result.
 * Those faults must fall through to the SEH handler untouched. */
static BOOL InKernel32OrNtdll(DWORD eip)
{
    static HMODULE k32, ntdll;
    HMODULE mod = NULL;

    if (!k32) {
        k32 = GetModuleHandleA("kernel32.dll");
        ntdll = GetModuleHandleA("ntdll.dll");
    }
    if (!eip) return FALSE;
    if (!GetModuleHandleExA(4 | 0x00000002 /*FROM_ADDRESS|UNCHANGED_REFCOUNT*/,
                            (LPCSTR)(ULONG_PTR)eip, &mod) || !mod)
        return FALSE;
    return (k32 && mod == k32) || (ntdll && mod == ntdll);
}

static BOOL AddrInAnyModule(DWORD addr)
{
    HMODULE mod = NULL;

    if (!addr) return FALSE;
    return GetModuleHandleExA(4 | 0x00000002,
                              (LPCSTR)(ULONG_PTR)addr, &mod) && mod != NULL;
}

static BOOL SysAvFullLog(void)
{
    static unsigned logged;

    if (logged < 3) {
        logged++;
        return TRUE;
    }
    return FALSE;
}

/* Per-faulting-EIP cap on the expensive avsite/stackcode dumps
 * (the wined3d read faults alone produced thousands). */
static BOOL AvDumpAllowed(DWORD eip)
{
    static DWORD table[32][2];
    static unsigned next;
    unsigned i;

    for (i = 0; i < 32; i++) {
        if (table[i][0] == eip) {
            table[i][1]++;
            return table[i][1] <= 8;
        }
    }
    i = next++ % 32;
    table[i][0] = eip;
    table[i][1] = 1;
    return TRUE;
}

/* Make the page holding 'addr' writable.  Never loops: VirtualProtect fails on
 * uncommitted memory, so a genuinely bogus pointer still goes unhandled. */
static BOOL MakePageWritable(ULONG_PTR addr)
{
    LPVOID page = (LPVOID)(addr & ~(ULONG_PTR)0xFFF);
    DWORD old;
    static unsigned freed_logged;

    if (VirtualProtect(page, 0x1000, PAGE_EXECUTE_READWRITE, &old)) {
        if (freed_logged++ < 8)
            OutputDebugStringA("AYODANCE_SHIM  freed rx page -> rwx\n");
        return TRUE;
    }
    if (VirtualProtect(page, 0x1000, PAGE_READWRITE, &old)) {
        if (freed_logged++ < 8)
            OutputDebugStringA("AYODANCE_SHIM  freed rx page -> rw\n");
        return TRUE;
    }
    return FALSE;
}



/* Draw-loop repair: at 0x9CB3B1 the login UI does `push [eax+edi]` with
 * eax = [obj+0x68], a dword array field that is NULL by the time the splash
 * transition runs.  Point eax at a zero page so the push reads 0 instead of
 * faulting; the draw helper then gets a 0 argument for that quad. */
static BOOL TryRepairDrawArray(PCONTEXT ctx)
{
    static unsigned char *fake;
    static unsigned repairs;
    HMODULE exe;
    DWORD site;
    const unsigned char *code;

    exe = GetModuleHandleA(NULL);
    if (!exe) exe = GetModuleHandleA("Audition.exe");
    if (!exe) return FALSE;
    site = (DWORD)(ULONG_PTR)exe + (0x009CB3B1 - 0x00400000);
    if (ctx->Eip != site || ctx->Eax != 0) return FALSE;

    code = (const unsigned char *)(ULONG_PTR)ctx->Eip;
    if (IsBadReadPtr(code, 3) || code[0] != 0xFF || code[1] != 0x34 || code[2] != 0x38)
        return FALSE;

    if (!fake)
        fake = (unsigned char *)VirtualAlloc(NULL, 0x4000,
                                             MEM_COMMIT | MEM_RESERVE,
                                             PAGE_READWRITE);
    if (!fake) return FALSE;
    ctx->Eax = (DWORD)(ULONG_PTR)fake;
    if (repairs++ < 4)
        OutputDebugStringA("AYODANCE_SHIM  repaired draw array (obj+0x68 null)\n");
    return TRUE;
}


/* Near-null struct deref (e.g. wined3d device sub-object at [device+0xAE0C]
 * is NULL, then [ebx+4] faults): point the zero base register at a zero page
 * so the load reads 0 and the following null check takes its skip path. */
static BOOL TryRepairNullBase(PCONTEXT ctx, PEXCEPTION_RECORD rec)
{
    static unsigned char *fake;
    static unsigned repairs;
    DWORD fault = (DWORD)rec->ExceptionInformation[1];
    DWORD *regs[6];
    unsigned i;

    if (rec->ExceptionInformation[0] != 0) return FALSE; /* reads only */
    if (fault >= 0x1000) return FALSE;
    if (InKernel32OrNtdll(ctx->Eip)) return FALSE;
    regs[0] = &ctx->Ebx; regs[1] = &ctx->Esi; regs[2] = &ctx->Edi;
    regs[3] = &ctx->Eax; regs[4] = &ctx->Ecx; regs[5] = &ctx->Edx;
    {
        /* Inside the backend libraries, masking a NULL with a zero page
         * only moves the crash downstream (garbage indices/floats).  Let the
         * true fault surface only when AYODANCE_UNMASK_BACKEND=1. */
        HMODULE mod = NULL;
        static int unmask = -1;
        if (unmask < 0) {
            char flag[8];
            unmask = GetEnvironmentVariableA("AYODANCE_UNMASK_BACKEND", flag, sizeof(flag)) ? 1 : 0;
        }
        if (!unmask) goto do_repair;
        static unsigned suppressed;
        if (GetModuleHandleExA(4, (LPCSTR)(ULONG_PTR)ctx->Eip, &mod) && mod &&
            (mod == GetModuleHandleA("wined3d.dll") ||
             mod == GetModuleHandleA("d3d9.dll"))) {
            if (suppressed++ < 4) {
                char line[128];
                char *q = line;
                q = Put(q, "AYODANCE_SHIM  null-base suppressed in backend eip=");
                q = PutHex(q, ctx->Eip);
                *q++ = '\n';
                *q = 0;
                LogRaw(line);
            }
            return FALSE;
        }
    }
do_repair:
    for (i = 0; i < 6; i++) {
        DWORD v = *regs[i];
        if (v < 0x10000 && fault >= v && fault - v < 0x1000) {
            if (!fake)
                fake = (unsigned char *)VirtualAlloc(NULL, 0x2000,
                                                     MEM_COMMIT | MEM_RESERVE,
                                                     PAGE_READWRITE);
            if (!fake) return FALSE;
            *regs[i] = (DWORD)(ULONG_PTR)fake;
            if (repairs++ < 8) {
                char line[160];
                char *p = line;
                p = Put(p, "AYODANCE_SHIM  repaired null base reg=");
                p = PutHex(p, i);
                p = Put(p, " fault=");
                p = PutHex(p, fault);
                *p++ = '\n';
                *p = 0;
                LogRaw(line);
            }
            return TRUE;
        }
    }
    return FALSE;
}


/* DXVK d3d9 refcount helper at RVA 0x914B0: `lock xadd [eax+4],ecx` faults
 * with eax=1 (Audition passes an object whose +0xC field is a count, not a
 * pointer) writing to address 5.  Jump straight to its store-and-return
 * tail (0x914D2: mov [edx],eax; xor eax,eax; ret 8). */
static BOOL TryRepairDxvkXadd(PCONTEXT ctx)
{
    static unsigned repairs;
    static int enabled = -1;
    if (enabled < 0) {
        char flag[8];
        enabled = GetEnvironmentVariableA("AYODANCE_DXVK_XADD", flag, sizeof(flag)) ? 1 : 0;
    }
    if (!enabled) return FALSE;
    HMODULE d3d9;
    DWORD site;
    const unsigned char *code;

    d3d9 = GetModuleHandleA("d3d9.dll");
    if (!d3d9) return FALSE;
    site = (DWORD)(ULONG_PTR)d3d9 + 0x914C9;
    if (ctx->Eip != site) return FALSE;
    code = (const unsigned char *)(ULONG_PTR)ctx->Eip;
    if (IsBadReadPtr(code, 5) || code[0] != 0xF0 || code[1] != 0x0F ||
        code[2] != 0xC1 || code[3] != 0x48 || code[4] != 0x04)
        return FALSE;
    /* The caller's object field [arg1+0xC] holds 1 (a count, not a pointer);
     * handing that back through *out poisons the caller.  Give it arg1
     * itself (the device object D3DX passed in) and jump to the
     * xor eax,eax; ret 8 tail. */
    if (ctx->Edx && !IsBadReadPtr((void *)(ULONG_PTR)ctx->Edx, 4) &&
        ctx->Ebp && !IsBadReadPtr((void *)(ULONG_PTR)(ctx->Ebp + 8), 4))
        *(DWORD *)(ULONG_PTR)ctx->Edx = *(DWORD *)(ULONG_PTR)(ctx->Ebp + 8);
    ctx->Eip = site + 11; /* 0x914D4: xor eax,eax */
    if (repairs++ < 8)
        OutputDebugStringA("AYODANCE_SHIM  repaired DXVK xadd refcount\n");
    return TRUE;
}

static BOOL TryRepairOps(PCONTEXT ctx, PEXCEPTION_RECORD rec)
{
    DWORD fault = (DWORD)rec->ExceptionInformation[1];
    DWORD ops = FindDeviceParentOps();
    DWORD regs[6];
    unsigned i;
    int off;

    /* Lobby texture load overwrites the cell with texture dimensions
     * (0x1603 seen in pin-clean2 _wined3d_texture_init call [eax+0xC]);
     * the old 0x1000 fault ceiling let that one through to SEH unwind
     * and exit.  The cell<0x10000 + displacement-8/12 + sibling checks
     * below already bound false positives. */
    if (!ops || fault >= 0x10000) return FALSE;
    regs[0] = ctx->Ecx; regs[1] = ctx->Eax; regs[2] = ctx->Edx;
    regs[3] = ctx->Esi; regs[4] = ctx->Edi; regs[5] = ctx->Ebx;

    for (i = 0; i < 6; i++)
    {
        DWORD base = regs[i];
        if (!base || base < 0x10000000 || base >= 0x40000000) continue;
        for (off = 0; off <= 4; off += 4)
        {
            DWORD cell, sibling;
            if (IsBadReadPtr((void *)(ULONG_PTR)(base + off), 4)) continue;
            cell = *(DWORD *)(ULONG_PTR)(base + off);
            if (cell >= 0x10000) continue;
            /* True ops faults: call [ops+8] / call [ops+0xC] with the cell
             * holding 1 or the refcount.  Anything else (disp 0/1/4-ish from
             * unrelated small fields) is a different bug -- don't touch it. */
            if (fault < cell || (fault - cell != 8 && fault - cell != 12)) continue;
            sibling = *(DWORD *)(ULONG_PTR)(base + (off ? 0 : 4));
            if (sibling >= 0x10000) continue;
            {
                char line[192];
                char *p = line;

                *(DWORD *)(ULONG_PTR)(base + off) = ops;
                ctx->Eax = ops;
                p = Put(p, "AYODANCE_SHIM  restored device_parent->ops=");
                p = PutHex(p, ops);
                p = Put(p, " at ");
                p = PutHex(p, base + off);
                p = Put(p, " (was ");
                p = PutHex(p, cell);
                p = Put(p, ", fault ");
                p = PutHex(p, fault);
                p = Put(p, ")\n");
                *p = 0;
                OutputDebugStringA(line);
                return TRUE;
            }
        }
    }
    return FALSE;
}

static volatile LONG g_in_handler;

static LONG CALLBACK ShimHandlerInner(PEXCEPTION_POINTERS ExceptionInfo);

static LONG CALLBACK ShimHandler(PEXCEPTION_POINTERS ExceptionInfo)
{
    /* Logging itself can fault on the very pointers it is trying to describe
     * (a notice string in freed memory took us down at t=9.26s).  Never let
     * the handler re-enter itself. */
    if (ExceptionInfo->ExceptionRecord->ExceptionCode != 0x80000004 &&
        InterlockedExchange(&g_in_handler, 1))
        return EXCEPTION_CONTINUE_SEARCH;
    {
        LONG r = ShimHandlerInner(ExceptionInfo);
        if (ExceptionInfo->ExceptionRecord->ExceptionCode != 0x80000004)
            InterlockedExchange(&g_in_handler, 0);
        return r;
    }
}

static LONG CALLBACK ShimHandlerInner(PEXCEPTION_POINTERS ExceptionInfo)
{
    PEXCEPTION_RECORD rec = ExceptionInfo->ExceptionRecord;
    PCONTEXT ctx = ExceptionInfo->ContextRecord;

    if (rec->ExceptionCode == 0x80000004 /* SINGLE_STEP */) {
        static unsigned steps;
        if (ctx->Eip >= 0x00400000 && ctx->Eip < 0x04400000 && steps < 3000) {
            char line[96];
            char *q = line;
            steps++;
            q = Put(q, "AYODANCE_SHIM  step eip=");
            q = PutHex(q, ctx->Eip);
            q = Put(q, " eax=");
            q = PutHex(q, ctx->Eax);
            *q++ = '\n';
            *q = 0;
            LogRaw(line);
        }
        if (steps < 3000)
            ctx->EFlags |= 0x100; /* resume tracing (also through proxy epilogue) */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const unsigned char *ip;
    unsigned short port;

    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        if (rec->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;

        BOOL sys_mod = InKernel32OrNtdll(ctx->Eip);

        if (!sys_mod || SysAvFullLog())
            LogAccessViolation(rec, ctx);
        if (!sys_mod && AvDumpAllowed(ctx->Eip)) {
            if (ctx->Eip >= 0x00400000 && ctx->Eip < 0x04400000)
                LogBytes("avsite", ctx->Eip - 0x40, 0x120);
            else if (ctx->Eip >= 0x00100000 && ctx->Eip < 0x80000000) {
                /* Execution landed in stack/heap data (e.g. the t=72s freeze:
                 * eip=044BF898 write=B41A00B7, no code dump captured then).
                 * Dump the bytes being executed and the stack qwords at Esp
                 * so the jump source can be identified offline. */
                LogBytes("stackcode", ctx->Eip - 0x20, 0xA0);
                LogHex("crashstack", ctx->Esp);
            }
        }
        if (ctx->Eip < 0x10000) {
            DWORD ebp = ctx->Ebp;
            unsigned i;
            LogHex("crashesp", ctx->Esp - 0x10);
            for (i = 0; i < 8 && ebp && !IsBadReadPtr((void *)(ULONG_PTR)ebp, 8); i++) {
                char line[128];
                char *q = line;
                q = Put(q, "AYODANCE_SHIM  crashchain[");
                q = PutHex(q, i);
                q = Put(q, "] ebp=");
                q = PutHex(q, ebp);
                q = Put(q, " ret=");
                q = PutHex(q, *(DWORD *)(ULONG_PTR)(ebp + 4));
                *q++ = '\n';
                *q = 0;
                LogRaw(line);
                ebp = *(DWORD *)(ULONG_PTR)ebp;
            }
        }

        /* device_parent ops corruption: wined3d/d3d9 load the ops pointer
         * into eax (`mov eax,[reg]` / `mov eax,[reg+4]`) and then call
         * [eax+0xC].  The cell ends up holding a small integer (1 fresh off
         * the device, the refcount later), so the call faults at a near-null
         * address.  Put the real table back and fix eax to match. */
        /* Call through a NULL function pointer (e.g. a wined3d table entry
         * that is null after our repairs): skip the callee by returning 0
         * to the pushed return address. */
        if (ctx->Eip < 0x10000 &&
            (DWORD)rec->ExceptionInformation[1] == ctx->Eip &&
            !IsBadReadPtr((void *)(ULONG_PTR)ctx->Esp, 4)) {
            DWORD ret = *(DWORD *)(ULONG_PTR)ctx->Esp;
            if (ret >= 0x00400000 && ret < 0x80000000) {
                static unsigned skips;
                if (skips++ < 20) {
                    char line[128];
                    char *q = line;
                    q = Put(q, "AYODANCE_SHIM  skipped null call, ret=");
                    q = PutHex(q, ret);
                    *q++ = '\n';
                    *q = 0;
                    LogRaw(line);
                }
                /* Do not pop the slot: if the transfer was a tail jmp (no
                 * return address pushed), consuming [esp] corrupts the
                 * caller's frame.  For a genuine call the leaked slot is
                 * discarded harmlessly by the caller's epilogue. */
                ctx->Eip = ret;
                ctx->Eax = 0;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        /* kernel32/ntdll faults: hand off to the SEH chain
         * untouched (probe faults must be answered by the
         * prober's own __except, not by our repairs). */
        if (sys_mod)
            return EXCEPTION_CONTINUE_SEARCH;
        /* Faulting EIP in no module (stack/heap garbage): do not
         * free-write the target page and continue executing data --
         * that path parked the main thread forever in
         * NtWaitForMultipleObjects. Let SEH take it instead. */
        if (!AddrInAnyModule(ctx->Eip))
            return EXCEPTION_CONTINUE_SEARCH;
        if (TryRepairDrawArray(ctx))
            return EXCEPTION_CONTINUE_EXECUTION;
        if (TryRepairDxvkXadd(ctx))
            return EXCEPTION_CONTINUE_EXECUTION;
        if (TryRepairOps(ctx, rec))
            return EXCEPTION_CONTINUE_EXECUTION;
        if (TryRepairNullBase(ctx, rec))
            return EXCEPTION_CONTINUE_EXECUTION;

        if (rec->ExceptionInformation[0] == 1)
        {
            LogHex("edx", ctx->Edx);
            LogHex("eax", ctx->Eax);
        }

        if (rec->ExceptionInformation[0] != 1 && RepairDeadTextureDecref(ctx))
            return EXCEPTION_CONTINUE_EXECUTION;

        if (rec->ExceptionInformation[0] != 1)
            return (InWined3d((DWORD)ctx->Eip)
                    && CommitZeroPage((ULONG_PTR)rec->ExceptionInformation[1]))
                    ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;

        return MakePageWritable((ULONG_PTR)rec->ExceptionInformation[1])
                ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }

    if (rec->ExceptionCode != EXCEPTION_PRIV_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;

    ip = (const unsigned char *)(ULONG_PTR)ctx->Eip;
    port = (unsigned short)(ctx->Edx & 0xFFFF);

    if (port != 0x5658 && port != 0x5856)
        return EXCEPTION_CONTINUE_SEARCH;

    if (ip[0] == 0xED || ip[0] == 0xEC) {
        ctx->Eip += 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if ((ip[0] == 0xE5 || ip[0] == 0xE4) && (ip[1] == 0x58 || ip[1] == 0x56)) {
        ctx->Eip += 2;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---------------------------------------------------------------------------
 * Device immortality.
 *
 * The client destroys its d3d9 device and only then keeps releasing textures
 * and swapchain state whose wined3d_device it just freed.  Windows tolerates
 * that (the freed block stays mapped long enough), wined3d does not: the
 * command stream is released with the device, so every later dereference of
 * device->cs lands in MEM_FREE memory.  Chasing those one by one means a new
 * fault class every time.
 *
 * Dam it at the source instead: the device refcount never reaches zero, so
 * wined3d_device_cleanup() never runs and every pointer the client still holds
 * stays valid.  One leaked device costs a few MB; the client survives.
 * ------------------------------------------------------------------------ */
static LONG g_decref_seen;
static LONG (__cdecl *g_realDeviceDecref)(void *);
static DWORD g_decref_t0;

static LONG __cdecl ShimDeviceDecref(void *device);

static LONG __cdecl ShimDeviceDecref(void *device)
{
    volatile LONG *ref = (volatile LONG *)device;
    LONG now;

    if (!device) return 0;
    {
        static int gate = -1;
        char flag[8];
        if (gate < 0)
            gate = GetEnvironmentVariableA("AYODANCE_DECREF_ALWAYS", flag, sizeof(flag)) ? 0 : 1;
        if (gate && g_realDeviceDecref && g_decref_t0 &&
            (DWORD)(GetTickCount() - g_decref_t0) > 5000)
            return g_realDeviceDecref(device); /* post-startup: destroy for real */
    }
    now = InterlockedIncrement(ref);
    if (g_decref_seen < 8) {
        char line[128];
        char *p = line;

        g_decref_seen++;
        p = Put(p, "AYODANCE_SHIM  device decref swallowed dev=");
        p = PutHex(p, (DWORD)(ULONG_PTR)device);
        p = Put(p, " ref=");
        p = PutHex(p, (DWORD)now);
        *p++ = '\n';
        *p = 0;
        LogRaw(line);
    }
    return now;
}


/* Fixed-function light stubs: both wined3d exports end in plain ret
 * (cdecl).  Returning WINED3D_OK without touching state avoids the
 * NULL light-table derefs during post-login scene setup; avatars just
 * lose hardware-light shading.  Env: AYODANCE_STUBLIGHT=1. */
static int StubSetLightEnable(void *a, void *b, void *c)
{
    (void)a; (void)b; (void)c;
    return 0;
}

static int StubSetLight(void *a, void *b)
{
    (void)a; (void)b;
    return 0;
}

static void InstallLightStubs(void)
{
    static BOOL done;
    HMODULE w3d;
    char flag[8];

    if (done) return;
    done = TRUE;
    if (!EnvDefaultOn("AYODANCE_STUBLIGHT", "AYODANCE_NO_STUBLIGHT"))
        return;
    w3d = GetModuleHandleA("wined3d.dll");
    if (!w3d) w3d = LoadLibraryA("wined3d.dll");
    if (!w3d) {
        LogRaw("AYODANCE_SHIM  wined3d.dll unavailable, light stubs skipped\n");
        return;
    }
    PatchExport(w3d, "wined3d_stateblock_set_light_enable", (void *)StubSetLightEnable);
    PatchExport(w3d, "wined3d_stateblock_set_light", (void *)StubSetLight);
    LogRaw("AYODANCE_SHIM  light stubs installed\n");
}


/* _wined3d_buffer_get_parent guard: Audition's stateblock code passes
 * counts/sizes where buffer pointers belong (wrapper-device fields read at
 * genuine-device offsets).  Return NULL parent for bogus buffers instead of
 * faulting inside wined3d; callers already null-check the result. */
typedef void *(WINAPI *pfnBufferGetParent)(void *);
static pfnBufferGetParent g_realBufferGetParent;

static int WINAPI FakeComStub(void)
{
    return 1;
}

static void *WINAPI HookBufferGetParent(void *buffer)
{
    if (!buffer || (DWORD)(ULONG_PTR)buffer < 0x10000 ||
        IsBadReadPtr((char *)buffer + 0x8C, 4)) {
        static unsigned bogus_logged;
        if (bogus_logged++ < 20) {
            char line[192];
            char *p = line;
            p = Put(p, "AYODANCE_SHIM  buffer_get_parent bogus arg=");
            p = PutHex(p, (DWORD)(ULONG_PTR)buffer);
            p = Put(p, " caller=");
            p = PutHex(p, (DWORD)(ULONG_PTR)__builtin_return_address(0));
            *p++ = '\n';
            *p = 0;
            LogRaw(line);
        }
        static unsigned char fake_parent[0x40];
        static void *fake_vtbl[32];
        static BOOL fake_ready;
        char flag[8];
        if (!fake_ready) {
            unsigned i;
            fake_ready = TRUE;
            for (i = 0; i < 32; i++) fake_vtbl[i] = (void *)FakeComStub;
            *(void **)&fake_parent[0] = fake_vtbl;
        }
        if (GetEnvironmentVariableA("AYODANCE_FAKEPARENT", flag, sizeof(flag)))
            return fake_parent;
        return NULL;
    }
    return g_realBufferGetParent(buffer);
}

static void InstallBufferGuard(void)
{
    static BOOL done;
    HMODULE w3d;
    void *t;
    char flag[8];

    if (done) return;
    done = TRUE;
    if (!EnvDefaultOn("AYODANCE_GUARDBUF", "AYODANCE_NO_GUARDBUF"))
        return;
    w3d = GetModuleHandleA("wined3d.dll");
    if (!w3d) w3d = LoadLibraryA("wined3d.dll");
    if (!w3d) return;
    t = (void *)GetProcAddress(w3d, "wined3d_buffer_get_parent");
    if (!t) {
        LogRaw("AYODANCE_SHIM  buffer_get_parent export not found\n");
        return;
    }
    g_realBufferGetParent = (pfnBufferGetParent)MakeTrampolineVar(t);
    if (g_realBufferGetParent)
        PatchExport(w3d, "wined3d_buffer_get_parent", (void *)HookBufferGetParent);
    LogRaw("AYODANCE_SHIM  buffer_get_parent guard installed\n");
}

static void InstallDeviceDecrefHook(void)
{
    HMODULE w3d;
    {
        char flag[8];
        if (GetEnvironmentVariableA("AYODANCE_DECREF_SWALLOW", flag, sizeof(flag)) &&
            flag[0] == '0') {
            LogRaw("AYODANCE_SHIM  device-decref swallow disabled by env\n");
            return;
        }
    }
    void *target;
    char line[128];
    char *p = line;

    w3d = GetModuleHandleA("wined3d.dll");
    if (!w3d) w3d = LoadLibraryA("wined3d.dll");
    if (!w3d) {
        LogRaw("AYODANCE_SHIM  wined3d.dll unavailable, decref hook skipped\n");
        return;
    }
    target = (void *)GetProcAddress(w3d, "wined3d_device_decref");
    if (!target) {
        LogRaw("AYODANCE_SHIM  wined3d_device_decref not exported\n");
        return;
    }
    g_realDeviceDecref = (LONG (__cdecl *)(void *))MakeTrampolineVar(target);
    g_decref_t0 = GetTickCount();
    PatchExport(w3d, "wined3d_device_decref", (void *)ShimDeviceDecref);
    p = Put(p, "AYODANCE_SHIM  device-decref hook -> ");
    p = PutHex(p, (DWORD)(ULONG_PTR)ShimDeviceDecref);
    p = Put(p, " over ");
    p = PutHex(p, (DWORD)(ULONG_PTR)target);
    *p++ = '\n';
    *p = 0;
    LogRaw(line);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        char flag[8];

        /* This DLL lives in the Proton runner as dwmapi.dll (exports
         * forwarded to dwmapi_orig), so Wine loads it into many processes.
         * Only initialize inside Audition.exe; everything else pass-through. */
        {
            char path[MAX_PATH];
            const char *base = path;
            DWORD n = GetModuleFileNameA(NULL, path, sizeof(path));
            if (n) {
                const char *q;
                for (q = path; *q; q++)
                    if (*q == '\\' || *q == '/') base = q + 1;
                /* case-insensitive compare with "Audition.exe" */
                static const char want[] = "audition.exe";
                unsigned i;
                int match = 1;
                for (i = 0; want[i]; i++) {
                    char c = base[i];
                    if (c >= 'A' && c <= 'Z') c += 32;
                    if (c != want[i]) { match = 0; break; }
                }
                if (match && base[i] == 0) goto game_process;
            }
            {
                typedef void (WINAPI *pfn_ODS)(LPCSTR);
                pfn_ODS ods = (pfn_ODS)(ULONG_PTR)GetProcAddress(
                    GetModuleHandleA("kernel32.dll"), "OutputDebugStringA");
                if (ods) ods("AYODANCE_SHIM dwmapi.dll loaded (non-game process, inert)\n");
            }
            return TRUE;
        }
game_process:
        DisableThreadLibraryCalls(hinst);
        OutputDebugStringA("AYODANCE_SHIM  loaded\n");
        AddVectoredExceptionHandler(1, ShimHandler);

        PatchExport(GetModuleHandleA("user32.dll"), "MessageBoxA", (void *)MsgBoxAThunk);
        PatchExport(GetModuleHandleA("user32.dll"), "MessageBoxW", (void *)HookMessageBoxW);
        PatchExport(GetModuleHandleA("kernel32.dll"), "ExitProcess", (void *)HookExitProcess);
        InstallExitIatHooks();
        InstallWaitAndExitThreadHooks();
        InstallDeviceDecrefHook();
        InstallLightStubs();
        InstallBufferGuard();
        InstallQuitHooks();
        InstallFakeXign();
        InstallXignFileHooks();
        InstallConnectShim();
        InstallNetLogShim();
        InstallD3dxUnwrap();
        InstallTraceHooks();

        if (GetEnvironmentVariableA("AYODANCE_NOHOOK", flag, sizeof(flag))) {
            OutputDebugStringA("AYODANCE_SHIM  AYODANCE_NOHOOK set, skipping xign trace hooks\n");
            return TRUE;
        }

        InstallXignTraceHooks();
    }

    return TRUE;
}

