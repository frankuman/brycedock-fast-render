/* brycerender.exe <scene.br3> <out.bmp> <WxH> [--tiles N] [--dpi N] [--timeout S] [--probe] [--stay]
 *
 * Starts Bryce 3D, injects brycehook.dll (same folder as this exe) once Bryce's main window
 * exists, and waits for Bryce to exit. The hook loads the scene and calls Render to Disk
 * directly (see tools/docs/bryce-internals.md). Exit code 0 = output written.
 *
 * --tiles N: N Bryce processes render the same scene; process k only traces its band of rows
 * (plus one row below, needed for the anti-aliasing edge test), and the bands are stitched.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TILES 64

static int fail(const char *msg) {
    fprintf(stderr, "brycerender: %s (err %lu)\n", msg, GetLastError());
    return 2;
}

/* Bryce's WinMain (0x5144d0) is single-instance: FindWindowA("CWinAppl", "Bryce 3D") and, if found,
 * hands its command line to that window via WM_COPYDATA and exits. We retitle our own instances so
 * the next one we start doesn't find them. */
#define BRYCE_CLASS "CWinAppl"
#define BRYCE_TITLE "Bryce 3D"
#define OUR_TITLE   "Bryce 3D [brycerender]"

typedef struct { DWORD pid; HWND wnd; } Find;

static BOOL CALLBACK find_bryce(HWND h, LPARAM l) {
    Find *f = (Find *)l;
    DWORD pid; char cls[32];
    GetWindowThreadProcessId(h, &pid);
    if (pid == f->pid && GetClassNameA(h, cls, sizeof cls) && !strcmp(cls, BRYCE_CLASS)) {
        f->wnd = h; return FALSE;
    }
    return TRUE;
}

/* Retitle every top-level CWinAppl window of pid still titled exactly "Bryce 3D" (there are several,
 * some hidden). Returns how many were renamed. */
typedef struct { DWORD pid; int n; } Retitle;
static BOOL CALLBACK retitle_one(HWND h, LPARAM l) {
    Retitle *r = (Retitle *)l;
    DWORD pid; char cls[32], t[64];
    GetWindowThreadProcessId(h, &pid);
    if (pid == r->pid && GetClassNameA(h, cls, sizeof cls) && !strcmp(cls, BRYCE_CLASS) &&
        GetWindowTextA(h, t, sizeof t) && !strcmp(t, BRYCE_TITLE)) {
        SetWindowTextA(h, OUR_TITLE); r->n++;
    }
    return TRUE;
}

/* Make sure the next Bryce we start won't find this one: retitle until FindWindowA has come up
 * empty for a full second (Bryce may create or retitle windows late in startup). */
static int hide_from_single_instance_check(HANDLE proc, DWORD pid) {
    int quiet = 0;
    for (int i = 0; i < 300 && quiet < 10; i++) {
        Retitle r = { pid, 0 };
        EnumWindows(retitle_one, (LPARAM)&r);
        quiet = FindWindowA(BRYCE_CLASS, BRYCE_TITLE) ? 0 : quiet + 1;
        if (WaitForSingleObject(proc, 100) == WAIT_OBJECT_0) return 0;
    }
    return quiet >= 10;
}

typedef struct {
    const char *mode, *dpi;
    char dll[MAX_PATH], scene[MAX_PATH];
    unsigned w, h;
} Job;

/* Start one hooked Bryce. Returns the process handle or NULL. */
static HANDLE start_bryce(const Job *j, const char *out, const char *rows, const char *log) {
    char buf[64], cmd[2 * MAX_PATH + 64];
    SetEnvironmentVariableA("BRYCEHOOK_MODE", j->mode);
    SetEnvironmentVariableA("BRYCEHOOK_OUT", out);
    SetEnvironmentVariableA("BRYCEHOOK_LOG", log);
    sprintf(buf, "%u", j->w); SetEnvironmentVariableA("BRYCEHOOK_W", buf);
    sprintf(buf, "%u", j->h); SetEnvironmentVariableA("BRYCEHOOK_H", buf);
    SetEnvironmentVariableA("BRYCEHOOK_DPI", j->dpi);
    SetEnvironmentVariableA("BRYCEHOOK_ROWS", rows);   /* NULL = whole image */
    /* Probe mode keeps the GUI path (scene on the command line); render mode loads via the hook. */
    int probe = !strcmp(j->mode, "probe");
    SetEnvironmentVariableA("BRYCEHOOK_SCENE", probe ? "" : j->scene);
    if (probe) snprintf(cmd, sizeof cmd, "\"C:\\Bryce3D\\Bryce 3D.exe\" \"%s\"", j->scene);
    else snprintf(cmd, sizeof cmd, "\"C:\\Bryce3D\\Bryce 3D.exe\"");

    STARTUPINFOA si; ZeroMemory(&si, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, "C:\\Bryce3D", &si, &pi)) {
        fail("CreateProcess failed"); return NULL;
    }
    CloseHandle(pi.hThread);

    Find f = { pi.dwProcessId, NULL };
    for (int i = 0; i < 600 && !f.wnd; i++) {
        if (WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0) { fail("Bryce exited during startup"); return NULL; }
        EnumWindows(find_bryce, (LPARAM)&f);
    }
    if (!f.wnd) { TerminateProcess(pi.hProcess, 1); fail("Bryce window never appeared"); return NULL; }
    if (!hide_from_single_instance_check(pi.hProcess, pi.dwProcessId)) {
        TerminateProcess(pi.hProcess, 1); fail("could not retitle Bryce's windows"); return NULL;
    }

    size_t n = strlen(j->dll) + 1;
    void *remote = VirtualAllocEx(pi.hProcess, NULL, n, MEM_COMMIT, PAGE_READWRITE);
    if (!remote || !WriteProcessMemory(pi.hProcess, remote, j->dll, n, NULL)) {
        TerminateProcess(pi.hProcess, 1); fail("write dll path"); return NULL;
    }
    HANDLE t = CreateRemoteThread(pi.hProcess, NULL, 0,
        (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA"),
        remote, 0, NULL);
    if (!t) { TerminateProcess(pi.hProcess, 1); fail("CreateRemoteThread failed"); return NULL; }
    WaitForSingleObject(t, 30000);
    DWORD mod = 0; GetExitCodeThread(t, &mod); CloseHandle(t);
    if (!mod) { TerminateProcess(pi.hProcess, 1); fail("LoadLibrary in Bryce failed"); return NULL; }
    return pi.hProcess;
}

/* --- BMP stitching (24-bit, bottom-up, as written by Bryce) --- */
typedef struct { unsigned char *data; long size; unsigned off, w, h, stride; } Bmp;

static int bmp_load(const char *path, Bmp *b) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); b->size = ftell(f); fseek(f, 0, SEEK_SET);
    b->data = malloc(b->size);
    int ok = b->data && fread(b->data, 1, b->size, f) == (size_t)b->size;
    fclose(f);
    if (!ok || b->size < 54 || b->data[0] != 'B' || b->data[1] != 'M') return 0;
    b->off = *(unsigned *)(b->data + 10);
    b->w = *(unsigned *)(b->data + 18);
    int hh = *(int *)(b->data + 22);
    unsigned short bpp = *(unsigned short *)(b->data + 28);
    if (hh <= 0 || bpp != 24) return 0;   /* only the format Bryce writes */
    b->h = hh;
    b->stride = (b->w * 3 + 3) & ~3u;
    return b->off + (long)b->stride * b->h <= b->size;
}

/* Copy image rows [y0,y1) (top-down numbering) from src into dst. */
static void bmp_copy_rows(Bmp *dst, const Bmp *src, unsigned y0, unsigned y1) {
    for (unsigned y = y0; y < y1; y++) {
        unsigned r = dst->h - 1 - y;
        memcpy(dst->data + dst->off + (size_t)r * dst->stride,
               src->data + src->off + (size_t)r * src->stride, dst->stride);
    }
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: brycerender <scene.br3> <out.bmp> <WxH> [--tiles N] [--dpi N] "
                        "[--timeout S] [--probe] [--stay]\n");
        return 2;
    }
    Job j = { "render", "72", "", "", 0, 0 };
    const char *out = argv[2];
    if (sscanf(argv[3], "%ux%u", &j.w, &j.h) != 2 || !j.w || !j.h) return fail("bad WxH");
    DWORD timeout_ms = 3600 * 1000;
    int tiles = 1, stripe = 16;
    const char *rows_override = NULL;   /* diagnostic: raw BRYCEHOOK_ROWS for a single process */
    const char *serve_port = NULL;      /* --serve PORT: start a warm server and return */
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--probe")) j.mode = "probe";
        else if (!strcmp(argv[i], "--stay")) j.mode = "render-stay";
        else if (!strcmp(argv[i], "--dpi") && i + 1 < argc) j.dpi = argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) timeout_ms = atoi(argv[++i]) * 1000;
        else if (!strcmp(argv[i], "--tiles") && i + 1 < argc) tiles = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stripe") && i + 1 < argc) stripe = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rows") && i + 1 < argc) rows_override = argv[++i];
        else if (!strcmp(argv[i], "--serve") && i + 1 < argc) { j.mode = "server"; serve_port = argv[++i]; }
        else { fprintf(stderr, "brycerender: unknown option %s\n", argv[i]); return 2; }
    }
    if (tiles < 1 || tiles > MAX_TILES || (unsigned)tiles > j.h) return fail("bad --tiles");
    if (stripe < 0) return fail("bad --stripe");   /* 0 = one contiguous band per tile */
    if (FindWindowA(BRYCE_CLASS, BRYCE_TITLE)) {
        fprintf(stderr, "brycerender: another Bryce 3D is running in this Wine prefix; a new instance "
                        "would hand its command line to it and exit. Close it first.\n");
        return 4;
    }

    char self[MAX_PATH], fullout[MAX_PATH];
    GetModuleFileNameA(NULL, self, sizeof self);
    strcpy(j.dll, self);
    strcpy(strrchr(j.dll, '\\') + 1, "brycehook.dll");
    GetFullPathNameA(out, sizeof fullout, fullout, NULL);
    GetFullPathNameA(argv[1], sizeof j.scene, j.scene, NULL);
    if (serve_port) {
        /* brycerender.exe - - 1x1 --serve PORT : start one warm render server and return */
        SetEnvironmentVariableA("BRYCEHOOK_PORT", serve_port);
        char log[MAX_PATH];
        snprintf(log, sizeof log, "E:\\brycerender\\server-%s.log", serve_port);
        strcpy(j.scene, "");
        HANDLE pr = start_bryce(&j, "", NULL, log);
        if (!pr) return 2;
        printf("server pid %lu port %s\n", GetProcessId(pr), serve_port);
        return 0;
    }
    if (GetFileAttributesA(j.scene) == INVALID_FILE_ATTRIBUTES) return fail("scene not found");
    DeleteFileA(fullout);

    char outs[MAX_TILES][MAX_PATH], logs[MAX_TILES][MAX_PATH];
    unsigned band[MAX_TILES + 1];
    HANDLE procs[MAX_TILES];
    for (int k = 0; k <= tiles; k++) band[k] = (unsigned)((unsigned long long)j.h * k / tiles);

    for (int k = 0; k < tiles; k++) {
        if (tiles == 1) {
            strcpy(outs[k], fullout);
            snprintf(logs[k], MAX_PATH, "%s.log", fullout);
        } else {
            snprintf(outs[k], MAX_PATH, "%s.tile%02d.bmp", fullout, k);
            snprintf(logs[k], MAX_PATH, "%s.tile%02d.log", fullout, k);
            DeleteFileA(outs[k]);
        }
        /* Each tile traces its own rows plus the row after each of its runs (AA looks one row
         * down). Default: round-robin stripes (balances cheap sky vs expensive terrain). */
        char rows[64];
        if (stripe > 0) snprintf(rows, sizeof rows, "stripes:%d:%d:%d", tiles, k, stripe);
        else snprintf(rows, sizeof rows, "%u:%u", band[k], band[k + 1] < j.h ? band[k + 1] : j.h - 1);
        procs[k] = start_bryce(&j, outs[k], tiles == 1 ? rows_override : rows, logs[k]);
        if (!procs[k]) {
            for (int i = 0; i < k; i++) TerminateProcess(procs[i], 1);
            return 2;
        }
    }

    DWORD t0 = GetTickCount();
    int rc = 0;
    for (int k = 0; k < tiles; k++) {
        DWORD left = timeout_ms > GetTickCount() - t0 ? timeout_ms - (GetTickCount() - t0) : 0;
        if (WaitForSingleObject(procs[k], left) != WAIT_OBJECT_0) {
            for (int i = k; i < tiles; i++) TerminateProcess(procs[i], 1);
            return fail("timed out waiting for render");
        }
        DWORD code = 1; GetExitCodeProcess(procs[k], &code); CloseHandle(procs[k]);
        if (code) { fprintf(stderr, "brycerender: tile %d: Bryce exit code %lu (see %s)\n", k, code, logs[k]); rc = (int)code; }
        else if (GetFileAttributesA(outs[k]) == INVALID_FILE_ATTRIBUTES) { fprintf(stderr, "brycerender: tile %d wrote no file\n", k); rc = 3; }
    }
    if (rc) return rc;

    if (tiles > 1) {
        Bmp dst, src;
        if (!bmp_load(outs[0], &dst) || dst.w != j.w || dst.h != j.h) return fail("tile 0 is not the expected BMP");
        for (int k = 1; k < tiles; k++) {
            if (!bmp_load(outs[k], &src) || src.w != dst.w || src.h != dst.h) return fail("tile BMP mismatch");
            if (stripe > 0) {
                for (unsigned y0 = (unsigned)k * stripe; y0 < j.h; y0 += (unsigned)tiles * stripe)
                    bmp_copy_rows(&dst, &src, y0, y0 + stripe < j.h ? y0 + stripe : j.h);
            } else bmp_copy_rows(&dst, &src, band[k], band[k + 1]);
            free(src.data);
        }
        FILE *f = fopen(fullout, "wb");
        if (!f || fwrite(dst.data, 1, dst.size, f) != (size_t)dst.size) return fail("writing stitched BMP");
        fclose(f);
        for (int k = 0; k < tiles; k++) DeleteFileA(outs[k]);
    }
    printf("%s\n", fullout);
    return 0;
}
