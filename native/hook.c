/* brycehook.dll - runs inside Bryce 3D.exe (injected by brycerender.exe).
 * All Bryce calls happen on Bryce's UI thread: we subclass the main window and
 * post ourselves a message, so work runs from Bryce's own message loop.
 * Addresses are for Bryce 3D.exe sha256 7cceb0d7...ebe7 (image base 0x400000, no ASLR).
 * Configuration comes from environment variables set by the launcher.
 */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

#define WM_BRYCEHOOK (WM_APP + 0x3b3)

/* --- Bryce internals (see tools/docs/bryce-internals.md) --- */
#define ADDR_RENDER_TO_DISK 0x00427960 /* int __thiscall(Doc*, uint32 wh[2], char rot90, int dpi) */
#define ADDR_OPEN_SCENE     0x00424de0 /* int __thiscall(Doc*, char interactive, CFileSp*, char) */
#define VSLOT_PUTFILE       (0x160 / 4)

typedef void *(__cdecl *Appl_t)(void);
typedef int (__thiscall *RenderToDisk_t)(void *doc, uint32_t *wh, char rot90, int dpi);
typedef long (__thiscall *PutFile_t)(void *app, void *io, char *flag, void *filters, int a, int b);
typedef long (__thiscall *FileSpSet_t)(void *fsp, const char *path, long a, long b);
typedef int (__thiscall *OpenScene_t)(void *doc, char interactive, void *fsp, char c);
typedef void (__thiscall *UiAfterLoad_t)(void *ui);
/* Per-pixel tracer: void __cdecl(float rgb[3], ctx, camera, int wh[2], uint x, uint y, uint nsamples).
 * The Render-to-Disk loop (0x428090) calls it from these two sites (row 0, rows 1..H-1). */
#define ADDR_TRACE_PIXEL    0x005d5170
static const uint32_t TRACE_CALL_SITES[] = { 0x0042830c, 0x00428451 };
typedef void (__cdecl *TracePixel_t)(float *rgb, void *ctx, void *cam, int *wh, unsigned x, unsigned y, unsigned n);
static int g_row0 = -1, g_row1 = -1; /* traced band, inclusive; -1 = whole image */
static int g_ntiles, g_tile, g_stripe;  /* stripe mode: rows in stripes of g_stripe, round-robin */

/* Rows this process must trace. AA of row y compares it with row y+1, so the first row of the
 * stripe after each of ours is traced too (and discarded by the stitcher). */
static int want_row(int y) {
    if (g_stripe > 0) {
        int s = y / g_stripe;
        if (s % g_ntiles == g_tile) return 1;
        return y % g_stripe == 0 && s > 0 && (s - 1) % g_ntiles == g_tile;
    }
    return g_row0 < 0 || (y >= g_row0 && y <= g_row1);
}
static unsigned long g_traced, g_skipped, g_aa_skipped;
static int g_cur_row = -1;   /* row most recently handed to the tracer */

/* AA edge test: char __cdecl(CImVector p00, p10, p01, p11, int threshold) -> 1 = supersample.
 * Called while the loop anti-aliases row (current row - 1). */
#define ADDR_AA_EDGE_TEST   0x005d9920
#define AA_CALL_SITE        0x004285ca
typedef char (__cdecl *EdgeTest_t)(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int thr);

static uint32_t g_wh[2];  /* requested size (also declared below; tentative definition) */
/* Rows this tile's output keeps (the stitcher takes these); margin rows are traced, not kept. */
static int keep_row(int y) {
    if (g_stripe > 0) return (y / g_stripe) % g_ntiles == g_tile;
    if (g_row0 < 0) return 1;
    return y >= g_row0 && (y < g_row1 || y == (int)g_wh[1] - 1);
}

static char __cdecl edge_band(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int thr) {
    if (!keep_row(g_cur_row - 1)) { g_aa_skipped++; return 0; }
    return ((EdgeTest_t)ADDR_AA_EDGE_TEST)(a, b, c, d, thr);
}

static void __cdecl trace_band(float *rgb, void *ctx, void *cam, int *wh, unsigned x, unsigned y, unsigned n) {
    g_cur_row = (int)y;
    if (!want_row((int)y)) {
        rgb[0] = rgb[1] = rgb[2] = 0.0f;   /* flat black: no AA edges inside skipped rows */
        g_skipped++;
        return;
    }
    g_traced++;
    ((TracePixel_t)ADDR_TRACE_PIXEL)(rgb, ctx, cam, wh, x, y, n);
}

static int redirect_call(uint32_t site, uint32_t expected_target, void *fn) {
    unsigned char *p = (unsigned char *)site;
    if (p[0] != 0xE8 || (uint32_t)(site + 5 + *(int32_t *)(p + 1)) != expected_target) return 0;
    DWORD old;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int32_t *)(p + 1) = (int32_t)((uint32_t)fn - (site + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return 1;
}

#define ADDR_UI_AFTER_LOAD  0x00438ee0 /* called on app+0x9c right after the startup Open */

static FILE *g_log;
static HWND g_wnd;
static WNDPROC g_oldproc;
static PutFile_t g_orig_putfile;
static FileSpSet_t g_fsp_set;
static char g_mode[32], g_out[MAX_PATH], g_scene[MAX_PATH];
static uint32_t g_wh[2];
static int g_dpi = 72, g_type = 0; /* 0 = BMP (observed from the GUI dialog) */

static void hlog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (g_log) { vfprintf(g_log, fmt, ap); fflush(g_log); }
    va_end(ap);
}

static void hexdump(const char *label, const void *p, int n) {
    const unsigned char *b = p;
    hlog("%s @%p:\n", label, p);
    for (int i = 0; i < n; i += 16) {
        hlog("  %04x:", i);
        for (int j = 0; j < 16 && i + j < n; j++) hlog(" %02x", b[i + j]);
        hlog("\n");
    }
}

static void *axiom(const char *sym) {
    HMODULE m = GetModuleHandleA("Axiom.dll");
    void *p = m ? (void *)GetProcAddress(m, sym) : NULL;
    if (!p) hlog("missing Axiom export %s\n", sym);
    return p;
}

static void *app(void) { return ((Appl_t)axiom("?Appl@CAppl@@SAPAV1@XZ"))(); }
/* app+0x9c = UI manager (this of 0x43b9b0 / 0x437b40); its +0xc0 table: [0]=menus [2]=document [3]=docwindow */
static void *doc_of(void *a) {
    char *ui_tbl = *(char **)((char *)a + 0x9c + 0xc0);
    if (IsBadReadPtr(ui_tbl, 16)) return NULL;
    return *(void **)(ui_tbl + 8);
}

static void patch_vslot(void *obj, int slot, void *fn, void **orig) {
    void **vt = *(void ***)obj;
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void *), PAGE_READWRITE, &old);
    if (orig) *orig = vt[slot];
    vt[slot] = fn;
    VirtualProtect(&vt[slot], sizeof(void *), old, &old);
}

/* Probe: log what Bryce's own Save dialog hands back. */
static long __thiscall putfile_logging(void *a, void *io, char *flag, void *filters, int x, int y) {
    long r = g_orig_putfile(a, io, flag, filters, x, y);
    hlog("PutFile -> %ld, flag=%d, type(short@0)=%d, path='%s'\n", r, flag ? *flag : -1,
         *(short *)io, (char *)io + 8);
    hexdump("CFileSp", io, 0x40);
    return r;
}

/* Headless: answer the Save dialog with our path. */
static long __thiscall putfile_headless(void *a, void *io, char *flag, void *filters, int x, int y) {
    (void)a; (void)filters; (void)x; (void)y;
    long r = g_fsp_set(io, g_out, 0, 0);
    if (g_type >= 0) *(short *)io = (short)g_type;
    if (flag) *flag = 0;
    hlog("PutFile(headless): Set -> %ld, type=%d, path='%s'\n", r, *(short *)io, (char *)io + 8);
    return 0;
}

static void do_probe(void) {
    void *a = app();
    void **vt = *(void ***)a;
    hlog("CAppl::Appl()=%p vtable=%p slot160=%p slot164=%p\n", a, vt, vt[0x160/4], vt[0x164/4]);
    char *tbl = *(char **)((char *)a + 0x9c + 0xc0);
    hlog("app+0x15c=%p\n", tbl);
    for (int i = 0; i < 8; i++) hlog("  [%d]=%p\n", i, ((void **)tbl)[i]);
    char *doc = doc_of(a);
    if (!doc || IsBadReadPtr(doc, 0x1000)) { hlog("doc pointer bad: %p\n", doc); return; }
    hlog("doc=%p vtable=%p size=%ux%u f84=%d f88=%d eb0=%#x\n", doc, *(void **)doc,
         *(uint32_t *)(doc + 0x254), *(uint32_t *)(doc + 0x258),
         *(int *)(doc + 0xf84), *(int *)(doc + 0xf88), *(uint32_t *)(doc + 0xeb0));
    patch_vslot(a, VSLOT_PUTFILE, (void *)putfile_logging, (void **)&g_orig_putfile);
    hlog("probe: PutFile wrapped; use Render to Disk in the GUI\n");
}

/* Same sequence as Bryce's startup load of default.br3 (0x43ba5a..0x43ba86). */
static int load_scene(void *a, char *doc) {
    static __attribute__((aligned(16))) char fsp[0x400]; /* CFileSp; observed path at +8 */
    memset(fsp, 0, sizeof fsp);
    long sr = g_fsp_set(fsp, g_scene, 0, 0);
    int rc = ((OpenScene_t)ADDR_OPEN_SCENE)(doc, 0, fsp, 0);
    ((UiAfterLoad_t)ADDR_UI_AFTER_LOAD)((char *)a + 0x9c);
    uint32_t *flags = (uint32_t *)(doc + 0x4d8);
    *flags = (*flags & ~0x40u) | 0x801u;
    hlog("Open('%s') Set->%ld rc=%d docsize=%ux%u\n", g_scene, sr, rc,
         *(uint32_t *)(doc + 0x254), *(uint32_t *)(doc + 0x258));
    return rc;
}

static void finish(int code) {
    if (strcmp(g_mode, "render-stay") != 0) {
        if (g_log) fclose(g_log);
        TerminateProcess(GetCurrentProcess(), code);
    }
}

static void do_render(void) {
    void *a = app();
    char *doc = doc_of(a);
    g_fsp_set = (FileSpSet_t)axiom("?Set@CFileSp@@QAEJQADJJ@Z");
    if (!doc || !g_fsp_set) { hlog("no doc / CFileSp::Set\n"); finish(90); return; }
    if (g_scene[0] && load_scene(a, doc) != 0) { finish(91); return; }
    if (g_row0 >= 0 || g_stripe > 0) {
        for (unsigned i = 0; i < sizeof TRACE_CALL_SITES / sizeof *TRACE_CALL_SITES; i++)
            if (!redirect_call(TRACE_CALL_SITES[i], ADDR_TRACE_PIXEL, (void *)trace_band)) {
                hlog("unexpected bytes at call site %#x\n", TRACE_CALL_SITES[i]); finish(92); return;
            }
        if (!redirect_call(AA_CALL_SITE, ADDR_AA_EDGE_TEST, (void *)edge_band)) {
            hlog("unexpected bytes at call site %#x\n", AA_CALL_SITE); finish(92); return;
        }
        if (g_stripe > 0) hlog("tile: stripes of %d rows, tile %d of %d\n", g_stripe, g_tile, g_ntiles);
        else hlog("tile: tracing rows %d..%d\n", g_row0, g_row1);
    }
    patch_vslot(a, VSLOT_PUTFILE, (void *)putfile_headless, (void **)&g_orig_putfile);
    hlog("render: doc=%p docsize=%ux%u -> %ux%u dpi=%d out='%s'\n", doc,
         *(uint32_t *)(doc + 0x254), *(uint32_t *)(doc + 0x258), g_wh[0], g_wh[1], g_dpi, g_out);
    DWORD t0 = GetTickCount();
    int rc = ((RenderToDisk_t)ADDR_RENDER_TO_DISK)(doc, g_wh, 0, g_dpi);
    hlog("RenderToDisk -> %d in %lu ms (traced %lu px, skipped %lu, AA tests skipped %lu)\n", rc,
         GetTickCount() - t0, g_traced, g_skipped, g_aa_skipped);
    patch_vslot(a, VSLOT_PUTFILE, (void *)g_orig_putfile, NULL);
    finish(rc == 0 ? 0 : 100 + (rc & 0x7f));
}

/* ------------------------------------------------------------------ server mode
 * A warm Bryce: jobs arrive over a localhost TCP socket (one line per connection), run on the UI
 * thread, and the process stays alive. Protocol:
 *   RENDER <scene>\t<out.bmp>\t<W>\t<H>\t<rows: "-" | "y0:y1" | "stripes:N:k:S">\n
 *        -> "OK <rc> <ms> <traced>\n" | "ERR <rc> <message>\n"
 *   PING -> "PONG <pid> <jobs>\n"        QUIT -> process exits
 */
static HANDLE g_job_done;
static int g_job_rc, g_jobs;
static DWORD g_job_ms;
static int g_sites_redirected;

static int redirect_all(void) {
    if (g_sites_redirected) return 1;
    for (unsigned i = 0; i < sizeof TRACE_CALL_SITES / sizeof *TRACE_CALL_SITES; i++)
        if (!redirect_call(TRACE_CALL_SITES[i], ADDR_TRACE_PIXEL, (void *)trace_band)) return 0;
    if (!redirect_call(AA_CALL_SITE, ADDR_AA_EDGE_TEST, (void *)edge_band)) return 0;
    g_sites_redirected = 1;
    return 1;
}

static void do_job(void) {      /* UI thread */
    void *a = app();
    char *doc = doc_of(a);
    g_traced = g_skipped = g_aa_skipped = 0;
    g_fsp_set = (FileSpSet_t)axiom("?Set@CFileSp@@QAEJQADJJ@Z");
    if (!doc || !g_fsp_set) { g_job_rc = 90; goto done; }
    if (!redirect_all()) { g_job_rc = 92; goto done; }
    if (load_scene(a, doc) != 0) { g_job_rc = 91; goto done; }
    doc = doc_of(a);
    patch_vslot(a, VSLOT_PUTFILE, (void *)putfile_headless, (void **)&g_orig_putfile);
    DWORD t0 = GetTickCount();
    int rc = ((RenderToDisk_t)ADDR_RENDER_TO_DISK)(doc, g_wh, 0, g_dpi);
    g_job_ms = GetTickCount() - t0;
    patch_vslot(a, VSLOT_PUTFILE, (void *)g_orig_putfile, NULL);
    hlog("job %d: '%s' -> '%s' %ux%u rows(%d:%d s%d/%d/%d) rc=%d %lu ms traced %lu\n", g_jobs, g_scene,
         g_out, g_wh[0], g_wh[1], g_row0, g_row1, g_stripe, g_ntiles, g_tile, rc, g_job_ms, g_traced);
    g_job_rc = rc == 0 ? 0 : 100 + (rc & 0x7f);
done:
    g_jobs++;
    SetEvent(g_job_done);
}

static int recv_line(SOCKET c, char *buf, int n) {
    int len = 0;
    while (len < n - 1) {
        int r = recv(c, buf + len, 1, 0);
        if (r <= 0) return -1;
        if (buf[len] == '\n') break;
        len++;
    }
    buf[len] = 0;
    if (len && buf[len - 1] == '\r') buf[--len] = 0;
    return len;
}

static void sendf(SOCKET c, const char *fmt, ...) {
    char out[256];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(out, sizeof out, fmt, ap);
    va_end(ap);
    send(c, out, n, 0);
}

static DWORD WINAPI server_thread(LPVOID p) {
    int port = (int)(intptr_t)p;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((u_short)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);   /* container-internal; published to host loopback only */
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) || listen(ls, 8)) {
        hlog("server: bind/listen on %d failed (%d)\n", port, WSAGetLastError());
        TerminateProcess(GetCurrentProcess(), 93);
    }
    hlog("server: listening on %d\n", port);
    for (;;) {
        SOCKET c = accept(ls, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
        char line[2048];
        if (recv_line(c, line, sizeof line) < 0) { closesocket(c); continue; }
        if (!strncmp(line, "PING", 4)) {
            sendf(c, "PONG %lu %d\n", GetCurrentProcessId(), g_jobs);
        } else if (!strncmp(line, "QUIT", 4)) {
            sendf(c, "BYE\n");
            closesocket(c);
            TerminateProcess(GetCurrentProcess(), 0);
        } else if (!strncmp(line, "RENDER ", 7)) {
            char *f[5] = {0};
            char *q = line + 7;
            for (int i = 0; i < 5 && q; i++) { f[i] = q; q = strchr(q, '\t'); if (q) *q++ = 0; }
            if (!f[4]) { sendf(c, "ERR 2 bad request\n"); closesocket(c); continue; }
            snprintf(g_scene, sizeof g_scene, "%s", f[0]);
            snprintf(g_out, sizeof g_out, "%s", f[1]);
            g_wh[0] = atoi(f[2]); g_wh[1] = atoi(f[3]);
            g_row0 = g_row1 = -1; g_stripe = g_ntiles = g_tile = 0;
            if (!strncmp(f[4], "stripes:", 8)) sscanf(f[4] + 8, "%d:%d:%d", &g_ntiles, &g_tile, &g_stripe);
            else if (strcmp(f[4], "-")) sscanf(f[4], "%d:%d", &g_row0, &g_row1);
            ResetEvent(g_job_done);
            PostMessageA(g_wnd, WM_BRYCEHOOK, 1, 0);
            WaitForSingleObject(g_job_done, INFINITE);
            if (g_job_rc == 0) sendf(c, "OK 0 %lu %lu\n", g_job_ms, g_traced);
            else sendf(c, "ERR %d render failed (see hook log)\n", g_job_rc);
        } else {
            sendf(c, "ERR 2 unknown command\n");
        }
        closesocket(c);
    }
    return 0;
}

static LRESULT CALLBACK hook_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_BRYCEHOOK) {
        if (w == 1) do_job();
        else if (!strcmp(g_mode, "probe")) do_probe();
        else if (!strcmp(g_mode, "server")) hlog("server: UI thread ready\n");
        else do_render();
        return 0;
    }
    return CallWindowProcA(g_oldproc, h, m, w, l);
}

static BOOL CALLBACK find_main(HWND h, LPARAM l) {
    DWORD pid; char t[64];
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && GetWindowTextA(h, t, sizeof t) &&
        !strncmp(t, "Bryce 3D", 8)) { *(HWND *)l = h; return FALSE; }
    return TRUE;
}

static DWORD WINAPI boot(LPVOID p) {
    (void)p;
    char logpath[MAX_PATH] = "E:\\brycehook.log";
    GetEnvironmentVariableA("BRYCEHOOK_LOG", logpath, sizeof logpath);
    g_log = fopen(logpath, "w");
    GetEnvironmentVariableA("BRYCEHOOK_MODE", g_mode, sizeof g_mode);
    GetEnvironmentVariableA("BRYCEHOOK_OUT", g_out, sizeof g_out);
    GetEnvironmentVariableA("BRYCEHOOK_SCENE", g_scene, sizeof g_scene);
    char buf[32];
    if (GetEnvironmentVariableA("BRYCEHOOK_W", buf, sizeof buf)) g_wh[0] = atoi(buf);
    if (GetEnvironmentVariableA("BRYCEHOOK_H", buf, sizeof buf)) g_wh[1] = atoi(buf);
    if (GetEnvironmentVariableA("BRYCEHOOK_DPI", buf, sizeof buf)) g_dpi = atoi(buf);
    if (GetEnvironmentVariableA("BRYCEHOOK_TYPE", buf, sizeof buf)) g_type = atoi(buf);
    if (GetEnvironmentVariableA("BRYCEHOOK_ROWS", buf, sizeof buf)) {
        if (!strncmp(buf, "stripes:", 8)) sscanf(buf + 8, "%d:%d:%d", &g_ntiles, &g_tile, &g_stripe);
        else sscanf(buf, "%d:%d", &g_row0, &g_row1);
    }
    hlog("brycehook loaded, mode=%s\n", g_mode);
    for (int i = 0; i < 600 && !g_wnd; i++) { EnumWindows(find_main, (LPARAM)&g_wnd); if (!g_wnd) Sleep(100); }
    if (!g_wnd) { hlog("main window not found\n"); return 1; }
    g_oldproc = (WNDPROC)SetWindowLongA(g_wnd, GWL_WNDPROC, (LONG)hook_proc);
    hlog("subclassed main window %p\n", g_wnd);
    PostMessageA(g_wnd, WM_BRYCEHOOK, 0, 0);
    if (!strcmp(g_mode, "server")) {
        g_job_done = CreateEventA(NULL, TRUE, FALSE, NULL);
        int port = GetEnvironmentVariableA("BRYCEHOOK_PORT", buf, sizeof buf) ? atoi(buf) : 9201;
        CloseHandle(CreateThread(NULL, 0, server_thread, (LPVOID)(intptr_t)port, 0, NULL));
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r) {
    (void)r;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        CloseHandle(CreateThread(NULL, 0, boot, NULL, 0, NULL));
    }
    return TRUE;
}
