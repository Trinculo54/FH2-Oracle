/* oracle: build a car the game's own way, offline, and get its PI from the game's own code.
   Maps forza_durango_release_final.exe at its base in this process (no game, no D3D), points its imports at
   the Windows/VC runtime DLLs, replaces its allocator and its built-in SQLite with ours, then runs:
     0x141056210  CCarDynamicsInit from the database (opened read-only)
     0x141046E00  ComputePI over the PI.xml lap
     0x141044DA0  the car-stats routine and its performance test (ORACLE_STATS=1)
   usage: oracle <exe> <gamedb.slt> <track.txt> <settings.txt> <car id | @jobfile>...
   prints "label id pi laptime" per car. See README.md. */
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sqlite3.h"

#define BASE 0x140000000ULL
#define AT(a) ((void *)(uintptr_t)(a))
#define G(type, a) (*(type *)AT(a))

static char g_names[4096][96];
static int g_verbose = 0;

static void print_stack(CONTEXT c);
static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e) {
    uintptr_t a = (uintptr_t)e->ExceptionRecord->ExceptionAddress;
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP) {   /* ORACLE_WATCH: a write to the watched float */
        CONTEXT *x = e->ContextRecord; DWORD64 d6 = x->Dr6;
        float *w = (float *)(uintptr_t)(d6 & 1 ? x->Dr0 : d6 & 2 ? x->Dr1 : d6 & 4 ? x->Dr2 : x->Dr3);
        fprintf(stderr, "watch: %p = %g (%08x) at %llx", (void *)w, *w, *(unsigned *)w, (unsigned long long)x->Rip);
        print_stack(*e->ContextRecord);
        e->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == 0x406D1388 || code == DBG_PRINTEXCEPTION_C || code == 0x4001000A) return EXCEPTION_CONTINUE_SEARCH;
    if ((a >> 32) == 0xBEEF) fprintf(stderr, "memory stream slot +0x%llx called\n", (unsigned long long)(a & 0xFFFF)), ExitProcess(3);
    if ((a >> 32) == 0xDEAD) fprintf(stderr, "unfilled import called: %s (from 0x%llx)\n", g_names[a & 0xFFF],
                                     (unsigned long long)*(uint64_t *)e->ContextRecord->Rsp);
    else fprintf(stderr, "fault 0x%lx at 0x%llx (rsp top 0x%llx) rcx=%llx rdx=%llx\n", code, (unsigned long long)a,
                 (unsigned long long)*(uint64_t *)e->ContextRecord->Rsp, (unsigned long long)e->ContextRecord->Rcx,
                 (unsigned long long)e->ContextRecord->Rdx);
    CONTEXT c = *e->ContextRecord;
    fprintf(stderr, "  stack:");
    for (int i = 0; i < 16; i++) {
        DWORD64 img; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &img, NULL);
        if (!rf) { c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8; }
        else { void *hd; DWORD64 fr; RtlVirtualUnwind(0, img, c.Rip, rf, &c, &hd, &fr, NULL); }
        if (!c.Rip) break;
        fprintf(stderr, " %llx", (unsigned long long)c.Rip);
    }
    fprintf(stderr, "\n");
    fflush(stdout);
    ExitProcess(3);
}

/* a watchdog: if the run hangs, print where the main thread is */
static HANDLE g_main;
static char g_job[64];   /* the job running now, for the hang report */
static void print_stack(CONTEXT c) {
    fprintf(stderr, "  stack: %llx", (unsigned long long)c.Rip);
    for (int i = 0; i < 20; i++) {
        DWORD64 img; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &img, NULL);
        if (!rf) { c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8; }
        else { void *hd; DWORD64 fr; RtlVirtualUnwind(0, img, c.Rip, rf, &c, &hd, &fr, NULL); }
        if (!c.Rip) break;
        fprintf(stderr, " %llx", (unsigned long long)c.Rip);
    }
    fprintf(stderr, "\n");
}
static DWORD WINAPI watchdog(void *arg) {
    Sleep((DWORD)(uintptr_t)arg);
    SuspendThread(g_main);
    CONTEXT c = {0}; c.ContextFlags = CONTEXT_FULL; GetThreadContext(g_main, &c);
    fprintf(stderr, "hang in job %s:\n", g_job); print_stack(c);
    ExitProcess(4);
}

static DWORD WINAPI set_watch(void *arg) {   /* ORACLE_WATCH=a[,b[,c[,d]]]: up to four 4-byte write watches */
    (void)arg;
    SuspendThread(g_main);
    CONTEXT c = {0}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS; GetThreadContext(g_main, &c);
    char buf[256]; snprintf(buf, sizeof buf, "%s", getenv("ORACLE_WATCH"));
    DWORD64 *dr[4] = {&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3}; int k = 0;
    c.Dr7 = 0;
    for (char *t = strtok(buf, ","); t && k < 4; t = strtok(NULL, ","), k++) {
        *dr[k] = strtoull(t, NULL, 16);
        c.Dr7 |= (1ull << (2 * k)) | (1ull << (16 + 4 * k)) | (3ull << (18 + 4 * k));   /* Lk, write, 4 bytes */
    }
    SetThreadContext(g_main, &c);
    ResumeThread(g_main);
    return 0;
}

/* ---- allocator: the game's heap needs its TLS and start-up; ours is a bump arena at a fixed address, so every
   run lays objects out the same (watchpoints and dumps can name addresses). Nothing is freed. */
static unsigned char *g_arena, *g_arena_top;
static void *arena_alloc(size_t n, size_t align) {
    if (!g_arena) {
        g_arena = VirtualAlloc(AT(0x200000000ULL), 0x40000000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!g_arena) { fprintf(stderr, "no arena\n"); ExitProcess(2); }
        g_arena_top = g_arena;
    }
    if (align < 16) align = 16;
    g_arena_top = (unsigned char *)(((uintptr_t)g_arena_top + align - 1) & ~(uintptr_t)(align - 1));
    void *p = g_arena_top; g_arena_top += n ? n : 1;
    if (g_arena_top > g_arena + 0x40000000) { fprintf(stderr, "arena full\n"); ExitProcess(2); }
    return p;   /* fresh pages are zero */
}
static void *my_new(size_t n) { return arena_alloc(n, 16); }
static void my_delete(void *p) { (void)p; }
static void *my_heap_get(void) { return (void *)1; }
static void *my_heap_alloc(void *h, size_t n, size_t align, int fl) { (void)h; (void)fl; return arena_alloc(n, align); }
static void my_heap_free(void *h, void *p) { (void)h; (void)p; }

/* MSVC's eh vector constructor iterator (not exported by today's runtimes under this name) */
static void my_eh_vec_ctor(void *p, size_t size, size_t count, void (*ctor)(void *), void (*dtor)(void *)) {
    (void)dtor; for (size_t i = 0; i < count; i++) ctor((char *)p + i * size);
}
static void my_eh_vec_dtor(void *p, size_t size, size_t count, void (*dtor)(void *)) {
    for (size_t i = count; i-- > 0;) dtor((char *)p + i * size);
}

static void patch_jump(uint64_t at, void *to) {
    unsigned char *p = AT(at);
    p[0] = 0x48; p[1] = 0xB8; memcpy(p + 2, &to, 8);   /* mov rax, imm64 */
    p[10] = 0xFF; p[11] = 0xE0;                         /* jmp rax */
}

/* redirect a rel32 call in the game to one of our functions, through a jump placed near the image */
static unsigned char *g_tramp;
static void redirect_call(uint64_t site, void *to) {
    if (!g_tramp) {
        for (uint64_t a = BASE - 0x10000; !g_tramp && a > BASE - 0x40000000; a -= 0x10000)
            g_tramp = VirtualAlloc(AT(a), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    static int used = 0;
    unsigned char *t = g_tramp + used; used += 16;
    t[0] = 0x48; t[1] = 0xB8; memcpy(t + 2, &to, 8); t[10] = 0xFF; t[11] = 0xE0;
    int32_t rel = (int32_t)((int64_t)(uintptr_t)t - (int64_t)(site + 5));
    memcpy(AT(site + 1), &rel, 4);
}

/* the lap, with the car's numbers printed first (ORACLE_PROBE=1 prints and skips the lap) */
typedef float(__cdecl *f_v)(void *);
typedef float(__cdecl *f_drag)(void *, float);
typedef float(__cdecl *f_drive)(void *, float, float, float, void *, float, float);
typedef float(__cdecl *f_lat)(void *, float, float *, float *, float, float, char, float *);
typedef float(__cdecl *f_brake)(void *, float, float *, float *, float, float, char);
/* ORACLE_SNAP=<dir>: before each of ComputePI's three laps, write <dir>/<id>_<run>.bin: memory regions the car
   methods read ([u64 addr][u32 len][bytes]...), then a zero-length region at address 1 followed by reference rows
   (v, lat, out3, brake, drag, drive(1,1), drive(0.3,0.7)) from the game's own methods, called as the lap calls them. */
static int g_snap_id, g_snap_run;
static void snap_region(FILE *o, const void *p, uint32_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p; fwrite(&a, 8, 1, o); fwrite(&n, 4, 1, o); fwrite(p, 1, n, o);
}
static void snap(unsigned char *L) {
    char fn[512]; snprintf(fn, sizeof fn, "%s/%d_%d.bin", getenv("ORACLE_SNAP"), g_snap_id, g_snap_run++);
    FILE *o = fopen(fn, "wb"); if (!o) return;
    void *car = *(void **)(L + 0x350); void **vt = *(void ***)car;
    unsigned char *Y = (unsigned char *)car - 0x3A0;
    snap_region(o, L, 0x410);
    snap_region(o, Y, 0x4000);
    snap_region(o, AT(0x14367AD70), 0x1000);              /* the physics settings static */
    if (*(void **)(Y + 0x170)) snap_region(o, *(unsigned char **)(Y + 0x170) + 0x200D0, 0x20);
    if (*(void **)(Y + 0xF60)) snap_region(o, *(void **)(Y + 0xF60), 0x800);
    static const int tyres[] = {0x19E0, 0x1E90, 0x2340, 0x27F0};
    for (int i = 0; i < 4; i++) if (*(void **)(Y + tyres[i])) snap_region(o, *(void **)(Y + tyres[i]), 0xA00);
    uint64_t one = 1; uint32_t zero = 0; fwrite(&one, 8, 1, o); fwrite(&zero, 4, 1, o);
    static float scratch[64];
    for (int i = 0; i < 40; i++) {
        float v = i < 26 ? i * 4.4726f : (i - 26) * 0.4f, o3 = -9, row[7];
        float lat = ((float (*)(void *, float, void *, void *, float, float, int, float *, void *, void *, void *))
                         vt[0x138 / 8])(car, v, NULL, NULL, 1, 1, 1, &o3, scratch, scratch, scratch);
        float br = ((float (*)(void *, float, void *, void *, float, float, int, void *, void *, void *))
                        vt[0x120 / 8])(car, v, NULL, NULL, 1, 1, 1, scratch, scratch, scratch);
        float dg = ((f_drag)vt[0xAF0 / 8])(car, v);
        float d1 = ((float (*)(void *, float, float, float, void *, float, float))vt[0x140 / 8])(car, v, 1, 1, NULL, 1, 1);
        float d2 = ((float (*)(void *, float, float, float, void *, float, float))vt[0x140 / 8])(car, v, 1, 1, NULL, 0.3f, 0.7f);
        row[0] = v; row[1] = lat; row[2] = o3; row[3] = br; row[4] = dg; row[5] = d1; row[6] = d2;
        fwrite(row, 4, 7, o);
    }
    fclose(o);
}

/* CCarDynamics::Init(car, init) as ComputePI calls it (0x1412BFF5C): with ORACLE_SNAP, save the (re-geared) init
   it builds the car from as <dir>/<id>_<run>.init */
static void my_cardyn_init(void *car, unsigned char *init, void *r8, void *r9) {
    if (getenv("ORACLE_SNAP")) {
        char fn[512]; snprintf(fn, sizeof fn, "%s/%d_%d.init", getenv("ORACLE_SNAP"), g_snap_id, g_snap_run);
        FILE *o = fopen(fn, "wb"); if (o) { fwrite(init, 1, 0x38F0, o); fclose(o); }
    }
    ((void (*)(void *, void *, void *, void *))AT(0x1412D11E0))(car, init, r8, r9);
    if (getenv("ORACLE_SNAP")) {   /* and after: SetTuningData has resolved the tune slots at +0x3800 */
        char fn[512]; snprintf(fn, sizeof fn, "%s/%d_%d.init2", getenv("ORACLE_SNAP"), g_snap_id, g_snap_run);
        FILE *o = fopen(fn, "wb"); if (o) { fwrite(init, 1, 0x38F0, o); fclose(o); }
    }
}

/* ORACLE_TYRE=<cases>: on the first lap's car, run UpdateFrictionModifiersTire 0x1412EEC00(car, wheel, dt) once per
   line and print the wheel's results (+0x158C..+0x15B4 of its 0x4B0 block) as float bits, then exit. A line:
   "w <wheel> dt <s> [vel <x> <y> <z>] [f|i|b <hex offset from the car object> <value>]...". vel is what the body's
   point-velocity method (vtable +0x9C0) returns; every case starts from the built car, fields set as given. */
static float g_vel[4];
static void *vel_stub(void *self, float *out, const float *pt) { (void)self; (void)pt; memcpy(out, g_vel, 16); return out; }
static void tyre_cases(unsigned char *Y) {
    static unsigned char base[0x4000]; static void *vt[0x200];
    memcpy(base, Y, sizeof base);
    memcpy(vt, *(void **)(Y + 0x3A0), sizeof vt);
    vt[0x9C0 / 8] = (void *)vel_stub;
    if (getenv("ORACLE_TYRE_DUMP")) {   /* what the update reads: car object, its 4 tyre models, the surface table */
        FILE *o = fopen(getenv("ORACLE_TYRE_DUMP"), "wb");
        snap_region(o, Y, 0x4000);
        for (int k = 0; k < 4; k++) snap_region(o, *(void **)(Y + 0x19E0 + k * 0x4B0), 0x1500);
        snap_region(o, *(void **)(*(unsigned char **)(Y + 0x170) + 0x200C0), 0x138 * 32);
        snap_region(o, AT(0x14367AD70), 0x1000);
        snap_region(o, *(unsigned char **)(Y + 0x170) + 0x200C0, 0x40);   /* world: surface table pointer, +0x1C */
        uint64_t one = 1; uint32_t zero = 0; fwrite(&one, 8, 1, o); fwrite(&zero, 4, 1, o); fclose(o);
    }
    int force = getenv("ORACLE_FORCE") != NULL;   /* ORACLE_FORCE=<cases>: the tyre force function instead, see below */
    FILE *f = fopen(force ? getenv("ORACLE_FORCE") : getenv("ORACLE_TYRE"), "r"); static char line[4096];
    while (f && fgets(line, sizeof line, f)) {
        memcpy(Y, base, sizeof base); *(void **)(Y + 0x3A0) = vt;
        int w = 0; float dt = 0, fa[4] = {0}, *wv = NULL, wold = 0, *sv_ = NULL, sold = 0; static unsigned char rsave[0x138]; int rsaved = 0; char *tok = strtok(line, " \t\r\n");
        while (tok) {
            if (!strcmp(tok, "w")) w = atoi(strtok(NULL, " \t\r\n"));
            else if (!strcmp(tok, "args")) for (int k = 0; k < 4; k++) fa[k] = strtof(strtok(NULL, " \t\r\n"), NULL);
            else if (!strcmp(tok, "s")) {   /* s <hex> <float>: PhysicsSettings static + hex, put back after the case */
                unsigned off = (unsigned)strtoul(strtok(NULL, " \t\r\n"), NULL, 16);
                sv_ = (float *)((unsigned char *)AT(0x14367AD70) + off); sold = *sv_; *sv_ = strtof(strtok(NULL, " \t\r\n"), NULL);
            }
            else if (!strcmp(tok, "r") || !strcmp(tok, "rb")) {   /* r/rb <hex> <value>: surface row 0 + hex (float/byte) */
                unsigned char *row = *(unsigned char **)(*(unsigned char **)(Y + 0x170) + 0x200C0);
                if (!rsaved) { memcpy(rsave, row, sizeof rsave); rsaved = 1; }
                unsigned off = (unsigned)strtoul(strtok(NULL, " \t\r\n"), NULL, 16); char *v = strtok(NULL, " \t\r\n");
                if (tok[1]) row[off] = (unsigned char)atoi(v); else *(float *)(row + off) = strtof(v, NULL);
            }
            else if (!strcmp(tok, "e")) {   /* e <hex> <float>: the world object *(car+0x170) + hex, put back after the case */
                unsigned off = (unsigned)strtoul(strtok(NULL, " \t\r\n"), NULL, 16);
                wv = (float *)(*(unsigned char **)(Y + 0x170) + off); wold = *wv; *wv = strtof(strtok(NULL, " \t\r\n"), NULL);
            }
            else if (!strcmp(tok, "dt")) dt = strtof(strtok(NULL, " \t\r\n"), NULL);
            else if (!strcmp(tok, "vel")) for (int k = 0; k < 3; k++) g_vel[k] = strtof(strtok(NULL, " \t\r\n"), NULL);
            else {
                unsigned off = (unsigned)strtoul(strtok(NULL, " \t\r\n"), NULL, 16); char *v = strtok(NULL, " \t\r\n");
                if (tok[0] == 'f') *(float *)(Y + off) = strtof(v, NULL);
                else if (tok[0] == 'i') *(int *)(Y + off) = atoi(v);
                else Y[off] = (unsigned char)atoi(v);
            }
            tok = strtok(NULL, " \t\r\n");
        }
        if (force) {   /* 0x1412B3610(car, wheel block, load, forward speed, sideways speed, slip speed, &out1, &out2):
                          print out1, out2, then the wheel block's 0x4B0 bytes as words */
            float o1 = 0, o2 = 0; unsigned char *W = Y + 0x1550 + w * 0x4B0;
            ((void (*)(void *, void *, float, float, float, float, float *, float *))AT(0x1412B3610))(Y, W, fa[0], fa[1], fa[2], fa[3], &o1, &o2);
            printf("%08x %08x", *(unsigned *)&o1, *(unsigned *)&o2);
            for (int o = 0; o < 0x4B0; o += 4) printf(" %08x", *(unsigned *)(W + o));
            printf("\n"); if (wv) *wv = wold; if (sv_) *sv_ = sold;
            if (rsaved) memcpy(*(unsigned char **)(*(unsigned char **)(Y + 0x170) + 0x200C0), rsave, sizeof rsave);
            continue;
        }
        ((void (*)(void *, unsigned long long, float))AT(0x1412EEC00))(Y, (unsigned long long)w, dt);
        for (unsigned o = 0x158C; o <= 0x15B4; o += 4) printf("%08x ", *(unsigned *)(Y + w * 0x4B0 + o));
        printf("\n");
    }
    fflush(stdout); exit(0);
}

static double my_lap(unsigned char *D) {
    if (getenv("ORACLE_WATCH")) fprintf(stderr, "lap starts, car object at %p\n", (unsigned char *)*(void **)(D + 0x350) - 0x3A0);
    if (getenv("ORACLE_SNAP")) snap(D);
    if (getenv("ORACLE_TYRE") || getenv("ORACLE_FORCE")) tyre_cases((unsigned char *)*(void **)(D + 0x350) - 0x3A0);
    if (getenv("ORACLE_PROBE")) {
        void *car = *(void **)(D + 0x350); void **vt = *(void ***)car;
        fprintf(stderr, "mass %.3f gears %u shift %.3f width %.2f cf %.3f sf %.3f tops", ((f_v)vt[0x2F8 / 8])(car),
                *(unsigned *)(D + 0x3F4), *(float *)(D + 0x3F0), *(float *)(D + 0x3F8), *(float *)(D + 0x3FC), *(float *)(D + 0x400));
        for (unsigned i = 0; i < *(unsigned *)(D + 0x3F4) && i < 8; i++) fprintf(stderr, " %.2f", ((float *)(D + 0x3B0))[i]);
        fprintf(stderr, "\n");
        unsigned char *dyn = (unsigned char *)car - 0x3A0;
        fprintf(stderr, "dyn %p  dyn+0x170 %p\n", dyn, *(void **)(dyn + 0x170));
        FILE *o = fopen("dyn.bin", "wb"); fwrite(dyn, 1, 0x4000, o); fclose(o);
        float vs[] = {2, 10, 20, 30, 45, 60, 80};
        static float scratch[64];
        for (int i = 0; i < 7; i++) {
            float v = vs[i], o3 = -9;
            /* as the lap table calls them (0x1410431A2, 0x1410431ED): no out pointers, scales 1, flag 1.
               Spare trailing arguments keep a callee that uses more stack slots off our frame. */
            float lat = ((float (*)(void *, float, void *, void *, float, float, int, float *, void *, void *, void *))
                             vt[0x138 / 8])(car, v, NULL, NULL, 1, 1, 1, &o3, scratch, scratch, scratch);
            float br = ((float (*)(void *, float, void *, void *, float, float, int, void *, void *, void *))
                            vt[0x120 / 8])(car, v, NULL, NULL, 1, 1, 1, scratch, scratch, scratch);
            float dr = ((float (*)(void *, float, float, float, void *, float, float, void *, void *, void *))
                            vt[0x140 / 8])(car, v, 1, 1, scratch, 1, 1, scratch, scratch, scratch);
            float dg = ((f_drag)vt[0xAF0 / 8])(car, v);
            fprintf(stderr, "v %5.1f", v);
            fprintf(stderr, "  drag %9.4f", dg);
            fprintf(stderr, "  drive %8.4f", dr);
            fprintf(stderr, "  lat %8.4f out3 %8.4f", lat, o3);
            fprintf(stderr, "  brake %8.4f\n", br);
        }
        return 0;
    }
    return ((double (*)(void *))AT(0x141066280))(D);
}

/* the stock-parts reader 0x14104D5F0(block, &db, ...), wrapped so the block it fills can be printed */
static void my_stock_parts(int *block, void *db, uint64_t p3) {
    ((void (*)(int *, void *, uint64_t))AT(0x14104D5F0))(block, db, p3);
    if (g_verbose) {
        fprintf(stderr, "stock block:");
        for (int i = 0; i < 45; i++) fprintf(stderr, " %d", block[i]);
        fprintf(stderr, "\n");
    }
}

static const char *alt_dlls(const char *dll) {
    if (!_stricmp(dll, "kernelx.dll")) return "kernel32.dll|kernelbase.dll|ntdll.dll|advapi32.dll|user32.dll";
    if (!_stricmp(dll, "MSVCR110.dll")) return "vcruntime140.dll|ucrtbase.dll|msvcrt.dll";
    if (!_stricmp(dll, "MSVCP110.dll")) return "msvcp140.dll";
    if (!_stricmp(dll, "combase.dll")) return "combase.dll";
    if (!_stricmp(dll, "WS2_32.dll")) return "ws2_32.dll";
    return "";
}

static int map_exe(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc(n); fread(d, 1, n, f); fclose(f);
    IMAGE_NT_HEADERS64 *nt = (void *)(d + ((IMAGE_DOS_HEADER *)d)->e_lfanew);
    if (n < 0x400 || nt->FileHeader.TimeDateStamp != 0x565501ED || nt->OptionalHeader.SizeOfImage != 0x3A18000) {
        fprintf(stderr, "%s is not the game build this works with (24 Nov 2015, TimeDateStamp 0x565501ED)\n", path);
        return 0;   /* every address here is for that one build */
    }
    unsigned char *m = VirtualAlloc(AT(BASE), nt->OptionalHeader.SizeOfImage, MEM_RESERVE | MEM_COMMIT,
                                    PAGE_EXECUTE_READWRITE);
    if (m != AT(BASE)) { fprintf(stderr, "cannot map at the exe's base\n"); return 0; }
    memcpy(m, d, nt->OptionalHeader.SizeOfHeaders);
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        memcpy(m + s[i].VirtualAddress, d + s[i].PointerToRawData,
               s[i].SizeOfRawData < s[i].Misc.VirtualSize ? s[i].SizeOfRawData : s[i].Misc.VirtualSize);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int k = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *id = (void *)(m + dir.VirtualAddress); id->Name; id++) {
        const char *dll = (char *)(m + id->Name);
        ULONGLONG *names = (void *)(m + (id->OriginalFirstThunk ? id->OriginalFirstThunk : id->FirstThunk));
        ULONGLONG *iat = (void *)(m + id->FirstThunk);
        for (int j = 0; names[j]; j++, k++) {
            const char *nm = names[j] & IMAGE_ORDINAL_FLAG64 ? "(ordinal)" : (char *)(m + (names[j] & 0x7FFFFFFF) + 2);
            snprintf(g_names[k & 0xFFF], 96, "%s!%s", dll, nm);
            void *p = NULL;
            if (strstr(nm, "?_L@YAXPEAX_K1P6AX0@Z2@Z") == nm + 1 || !strcmp(nm, "??_L@YAXPEAX_K1P6AX0@Z2@Z")) p = my_eh_vec_ctor;
            else if (!strcmp(nm, "??_M@YAXPEAX_K1P6AX0@Z@Z")) p = my_eh_vec_dtor;
            else {
                char list[256]; strcpy(list, alt_dlls(dll));
                for (char *t = strtok(list, "|"); t && !p; t = strtok(NULL, "|")) {
                    HMODULE h = LoadLibraryA(t);
                    if (h) p = (void *)GetProcAddress(h, nm);
                }
            }
            if (!p) {
                p = (void *)(uintptr_t)(0xDEAD00000000ULL | (k & 0xFFF));
                if (g_verbose) fprintf(stderr, "unresolved %s\n", g_names[k & 0xFFF]);
            }
            iat[j] = (ULONGLONG)p;
        }
    }
    IMAGE_DATA_DIRECTORY ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    RtlAddFunctionTable((PRUNTIME_FUNCTION)(m + ex.VirtualAddress), ex.Size / sizeof(RUNTIME_FUNCTION), BASE);
    free(d);
    return 1;
}

/* ---- files: 0x1412D84A0 loads a file named by the std::string at obj+0 and hands its bytes to 0x1412DBC10.
   Ours reads it from the game folder: the exe's own folder, which holds "media" (or ORACLE_MEDIA). */
static char g_media[512];
static void *read_game_file(const char *gp, long *len) {
    const char *m = NULL;
    for (const char *c = gp; *c && !m; c++) if (!_strnicmp(c, "media", 5)) m = c;
    char path[600];
    snprintf(path, sizeof path, "%s\\%s", g_media, m ? m : gp);
    for (char *c = path; *c; c++) if (*c == '/') *c = '\\';
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "file not found: %s (asked %s)\n", path, gp); return NULL; }
    fseek(f, 0, SEEK_END); *len = ftell(f); fseek(f, 0, SEEK_SET);
    void *p = my_new(*len + 16); fread(p, 1, *len, f); fclose(f);
    if (g_verbose) fprintf(stderr, "read %s (%ld bytes)\n", path, *len);
    return p;
}
/* a read-only in-memory stream for IOSys::CXMLStream (0x1411E0FB0): addref +0x10, release +0x18,
   name +0x48, read +0x90, is-reading +0xB8, size +0xD8; any other slot faults at 0xBEEF0000000|slot */
typedef struct { void **vt; unsigned char *p; long len, pos; } MemStream;
static int64_t ms_ref(MemStream *m) { (void)m; return 1; }
static void *ms_name(MemStream *m, unsigned char *out) { (void)m; memset(out, 0, 0x20); *(uint64_t *)(out + 0x18) = 15; return out; }
static int64_t ms_read(MemStream *m, void *buf, int64_t n) {
    if (n > m->len - m->pos) n = m->len - m->pos;
    memcpy(buf, m->p + m->pos, n); m->pos += n; return n;
}
static char ms_true(MemStream *m) { (void)m; return 1; }
static int64_t ms_size(MemStream *m) { return m->len; }
static void *g_msvt[64];
static char my_load_physics_file(unsigned char *obj) {
    if (!*(uint64_t *)(obj + 0x10)) return 0;
    const char *gp = *(uint64_t *)(obj + 0x18) >= 16 ? *(char **)obj : (char *)obj;
    long len; void *p = read_game_file(gp, &len);
    if (!p) return 0;
    if (!g_msvt[0]) {
        for (int i = 0; i < 64; i++) g_msvt[i] = (void *)(uintptr_t)(0xBEEF00000000ULL | (i * 8));
        g_msvt[2] = g_msvt[3] = (void *)ms_ref; g_msvt[9] = (void *)ms_name; g_msvt[18] = (void *)ms_read;
        g_msvt[23] = (void *)ms_true; g_msvt[27] = (void *)ms_size;
    }
    MemStream *ms = my_new(sizeof *ms); ms->vt = g_msvt; ms->p = p; ms->len = len;
    void *xs = my_new(0x400), *msp = ms;
    ((void (*)(void *, void **))AT(0x1411E0FB0))(xs, &msp);   /* IOSys::CXMLStream over our bytes */
    ((void (*)(void *, void *))AT(0x1412DBC10))(obj, xs);
    obj[0x20] = 1;
    return 1;
}

/* ---- the database: a CDatabase whose SQLite is ours */
static sqlite3 *g_db;
static void fn_one(sqlite3_context *c, int n, sqlite3_value **v) { (void)n; (void)v; sqlite3_result_int(c, 1); }
static int my_prepare(sqlite3 *db, const char *sql, int n, sqlite3_stmt **st, const char **tail) {
    int rc = sqlite3_prepare_v2(db, sql, n, st, tail);
    if (g_verbose > 1) fprintf(stderr, "SQL %s\n", sql);
    if (rc) fprintf(stderr, "SQL error %d %s in: %s\n", rc, sqlite3_errmsg(db), sql);
    return rc;
}
static ULONG __stdcall db_addref(void *p) { (void)p; return 1; }
static void *g_dbvt[0x40];
static unsigned char g_dbobj[0x200];

/* ---- PhysicsSettings: the static CPhysicsSettings at 0x14367AD70 (0x878 bytes, defaults from 0x1412DEE10).
   The game registers the ini names on its CGamePhysicsSettings (Init 0x14104E390) and copies the first 0x878
   bytes here (0x1412E2710). settings.txt: "offset type value" lines, offsets from that object. */
static void load_settings(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "no settings file %s\n", path); return; }
    unsigned off; char type; double v; int n = 0; char line[256];
    while (fgets(line, sizeof line, f)) {       /* a line at a time: one odd value ("0.6f") can't shift the rest */
        if (sscanf(line, "%x %c %lf", &off, &type, &v) != 3) continue;
        if (off >= 0x878) continue;   /* CGamePhysicsSettings' own part, never copied to the physics */
        void *p = AT(0x14367AD70ULL + off);
        if (type == 'f') *(float *)p = (float)v;
        else if (type == 'i') *(int *)p = (int)v;
        else if (type == 'b') *(unsigned char *)p = v != 0;
        n++;
    }
    fclose(f);
    if (g_verbose) fprintf(stderr, "%d settings set\n", n);
}

/* ---- PI inputs (CCarPIPhysicsSim): segments vector, then the PI.xml numbers */
typedef struct {
    float *seg_begin, *seg_end, *seg_cap;   /* +0x00 vector of 0x20-byte segments */
    float min_t, max_t;                     /* +0x18, +0x1C */
    float gears[8];                         /* +0x20 RedlineSpeedMPH x 0.44704 */
    unsigned ngears;                        /* +0x40 */
    float width, track_fric;                /* +0x44, +0x48 */
    float corner[3], straight[3], laptime[3]; /* +0x4C FWD/RWD/AWD */
} PIInputs;

typedef void(__cdecl *segfn)(float *seg, float width);
typedef void(__cdecl *initfn)(void *init, void **db, void *cfg, void *str, void *p5, char p6, char p7, char p8);
typedef double(__cdecl *pifn)(PIInputs *in, void *init, double modifier, void *p4, float *p5, void *p6);

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: oracle <exe> <gamedb.slt> <track.txt> <settings.txt> <car id>...\n"); return 2; }
    if (getenv("ORACLE_VERBOSE")) g_verbose = atoi(getenv("ORACLE_VERBOSE"));
    snprintf(g_media, sizeof g_media, "%s", getenv("ORACLE_MEDIA") ? getenv("ORACLE_MEDIA") : argv[1]);
    if (!getenv("ORACLE_MEDIA")) {   /* the exe's folder */
        char *cut = NULL;
        for (char *c = g_media; *c; c++) if (*c == '\\' || *c == '/') cut = c;
        if (cut) *cut = 0; else strcpy(g_media, ".");
    }
    if (!map_exe(argv[1])) return 2;
    AddVectoredExceptionHandler(1, on_fault);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (getenv("ORACLE_WATCH")) {
        HANDLE h = CreateThread(NULL, 0, set_watch, (void *)(uintptr_t)strtoull(getenv("ORACLE_WATCH"), NULL, 16), 0, NULL);
        WaitForSingleObject(h, INFINITE);
    }
    CreateThread(NULL, 0, watchdog, (void *)(uintptr_t)(getenv("ORACLE_WATCHDOG") ? atoi(getenv("ORACLE_WATCHDOG")) : 60000), 0, NULL);
    patch_jump(0x1403229C0, my_new);             /* operator new */
    patch_jump(0x14031C7B0, my_delete);          /* operator delete */
    patch_jump(0x14125F380, my_heap_get);        /* the thread's heap */
    patch_jump(0x14125D850, my_heap_alloc);      /* heap alloc (heap, size, align, flags) */
    patch_jump(0x14125E270, my_heap_free);       /* heap free (heap, ptr) */
    redirect_call(0x141047587, my_lap);           /* ComputePI's call to the lap driver */
    redirect_call(0x1412BFF5C, my_cardyn_init);
    redirect_call(0x141056753, my_stock_parts);  /* the loader's call to the stock-parts reader */
    patch_jump(0x1412D84A0, my_load_physics_file);   /* a physics data file, through the game's file depot */
    patch_jump(0x14003D710, my_prepare);         /* sqlite3_prepare_v2 */
    patch_jump(0x1400203B0, sqlite3_column_count);
    patch_jump(0x140020840, sqlite3_column_name);
    patch_jump(0x140020960, sqlite3_column_decltype);
    patch_jump(0x14001EEE0, sqlite3_step);
    patch_jump(0x140020800, sqlite3_column_type);
    patch_jump(0x140020690, sqlite3_column_int64);
    patch_jump(0x140020600, sqlite3_column_double);
    patch_jump(0x1400206E0, sqlite3_column_text);
    patch_jump(0x14001AB40, sqlite3_finalize);
    ((void (*)(void))AT(0x14017E500))();        /* lap table statics */
    ((void (*)(void))AT(0x14017E4D0))();
    ((void (*)(void))AT(0x14017E4B0))();
    ((void (*)(void))AT(0x1401846A0))();        /* PhysicsSettings' constructor: every default (0x1412DEE10) */
    load_settings(argv[4]);                      /* then the ini on top, as the game does */

    if (sqlite3_open_v2(argv[2], &g_db, SQLITE_OPEN_READONLY, NULL)) { fprintf(stderr, "cannot open db\n"); return 2; }
    sqlite3_create_function(g_db, "IsCarInstalled", -1, SQLITE_UTF8, NULL, fn_one, NULL, NULL);
    memcpy(g_dbvt, AT(0x142E7AF18), sizeof g_dbvt);   /* CDatabase's vtable, with no-op ref counting */
    g_dbvt[2] = g_dbvt[3] = (void *)db_addref;
    *(void ***)g_dbobj = g_dbvt;
    *(sqlite3 **)(g_dbobj + 0x10) = g_db;
    InitializeCriticalSection((CRITICAL_SECTION *)(g_dbobj + 0x18));

    /* track */
    /* track.txt (make_inputs.py writes it from PI.xml): the width, then optional "min", "max", "friction", "corner",
       "straight", "laptime" (FWD RWD AWD) and "gears" (RedlineSpeedMPH each) lines, and one "straight radius angle"
       line per segment. Lines left out keep the stock PI.xml's values below. */
    static PIInputs in; static float segs[64][8]; int n = 0, have_width = 0;
    float mph[8] = {44, 72, 100, 131, 155, 180, 215, 255}; unsigned ngears = 8;
    in.min_t = 138; in.max_t = 243;
    in.track_fric = 1;   /* the stock PI.xml has none: the ctor default (0x1410428E0) */
    in.corner[0] = 0.91f; in.corner[1] = 0.85f; in.corner[2] = 1.0f;
    for (int i = 0; i < 3; i++) in.straight[i] = in.laptime[i] = 1.0f;
    FILE *t = fopen(argv[3], "r");
    if (!t) { fprintf(stderr, "no track file %s\n", argv[3]); return 2; }
    char tl[512];
    while (fgets(tl, sizeof tl, t)) {
        float a[8]; char key[16]; int k = 0;
        if (sscanf(tl, " %15[a-z]", key) == 1) {
            char *p = strstr(tl, key) + strlen(key), *e;
            for (float v; k < 8 && (v = strtof(p, &e), e != p); p = e) a[k++] = v;
            if (!strcmp(key, "min") && k == 1) in.min_t = a[0];
            else if (!strcmp(key, "max") && k == 1) in.max_t = a[0];
            else if (!strcmp(key, "friction") && k == 1) in.track_fric = a[0];
            else if (!strcmp(key, "corner") && k == 3) memcpy(in.corner, a, sizeof in.corner);
            else if (!strcmp(key, "straight") && k == 3) memcpy(in.straight, a, sizeof in.straight);
            else if (!strcmp(key, "laptime") && k == 3) memcpy(in.laptime, a, sizeof in.laptime);
            else if (!strcmp(key, "gears") && k >= 1) { ngears = (unsigned)k; memcpy(mph, a, k * sizeof *a); }
            else { fprintf(stderr, "%s: can't read the line: %s", argv[3], tl); return 2; }
            continue;
        }
        k = sscanf(tl, "%f %f %f", &a[0], &a[1], &a[2]);
        if (k <= 0) continue;
        if (k == 1 && !have_width) { in.width = a[0]; have_width = 1; continue; }
        if (k != 3 || !have_width || n == 64) { fprintf(stderr, "%s: can't read the line: %s", argv[3], tl); return 2; }
        segs[n][0] = a[0]; segs[n][1] = a[1]; segs[n][2] = a[2];
        ((segfn)AT(0x141045BE0))(segs[n], in.width); n++;
    }
    fclose(t);
    if (!n) { fprintf(stderr, "%s: no track segments\n", argv[3]); return 2; }
    for (int i = 0; i < n; i++) { segs[i][0] -= segs[(i + n - 1) % n][7]; if (segs[i][0] < 50.0f) segs[i][0] = 50.0f; }
    in.seg_begin = segs[0]; in.seg_end = in.seg_cap = segs[n];
    for (unsigned i = 0; i < ngears; i++) in.gears[i] = mph[i] * 0.44703999161720276f;
    in.ngears = ngears;

    ((void (*)(void))AT(0x1412BFAB0))();         /* the physics factory (global 0x14367BAB8) */
    {   /* the physics materials (global 0x14365D708), as CForza's start-up does at 0x140F656BD */
        void *mat = my_new(0x50), *db = g_dbobj; unsigned char flag = 0;
        ((void *(*)(void *))AT(0x1410435B0))(mat);
        G(void *, 0x14365D708) = mat;
        ((void (*)(void *, void **, char, char))AT(0x141056100))(&flag, &db, 0, 0);
    }

    /* jobs: a plain id is that car, stock. "@file" reads lines "<label> <id> [P <43 part ids>] [T <44 tune floats>] [W <wheel id>]".
       Part ids go in the 43 slots of the parts block (cfg+0xC; order in ORACLE.md, the last is MotorParts); the tune floats are the 0xB0
       block at cfg+0xB8 (slider positions 0..1, -1 = the car's default). The wheel id is cfg+8 (-1: Data_Car.StockWheelID;
       the loader copies cfg+4.. to rbp+0x920 at 0x14105675D and reads +4 of that at 0x1410582F0); only with P. */
    static char line[8192];
    FILE *jobs = NULL; int ai = 5;
    for (;;) {
        char label[64]; int id, have_parts = 0, have_tune = 0, parts[43], wheel = -1; float tune[44];
        if (jobs && fgets(line, sizeof line, jobs)) {
            char *p = line, *e; int n;
            if (sscanf(p, "%63s %d%n", label, &id, &n) < 2) continue;
            p += n;
            while (*p) {
                while (*p == ' ' || *p == '\t') p++;
                if (*p == 'P') { p++; for (int i = 0; i < 43; i++) { parts[i] = (int)strtol(p, &e, 10); p = e; } have_parts = 1; }
                else if (*p == 'T') { p++; for (int i = 0; i < 44; i++) { tune[i] = strtof(p, &e); p = e; } have_tune = 1; }
                else if (*p == 'W') { wheel = (int)strtol(p + 1, &e, 10); p = e; }
                else break;
            }
        } else {
            if (jobs) { fclose(jobs); jobs = NULL; }
            if (ai >= argc) break;
            if (argv[ai][0] == '@') { jobs = fopen(argv[ai++] + 1, "r"); if (!jobs) { fprintf(stderr, "no job file\n"); return 2; } continue; }
            id = atoi(argv[ai]); snprintf(label, sizeof label, "%s", argv[ai]); ai++;
        }
        snprintf(g_job, sizeof g_job, "%s", label);
        {   /* an id with no Data_Car row would crash the loader */
            sqlite3_stmt *q; int found = 0;
            if (!sqlite3_prepare_v2(g_db, "SELECT 1 FROM Data_Car WHERE Id=?", -1, &q, NULL)) {
                sqlite3_bind_int(q, 1, id); found = sqlite3_step(q) == SQLITE_ROW; sqlite3_finalize(q);
            }
            if (!found) { fprintf(stderr, "%s: no car %d in the database, skipped\n", label, id); continue; }
        }
        unsigned char *init = my_new(0x3A00);
        if (getenv("ORACLE_WATCH")) fprintf(stderr, "init at %p\n", (void *)init);
        if (g_verbose) fprintf(stderr, "init %p\n", init);
        unsigned char cfg[0x180] = {0};
        *(int *)cfg = id;
        int *block = (int *)(cfg + 4);             /* -1, -1, then 43 slots (as the stock reader fills it) */
        for (int i = 0; i < 45; i++) block[i] = -1;
        if (have_parts) for (int i = 0; i < 43; i++) block[2 + i] = parts[i];
        if (have_parts) block[1] = wheel;   /* the stock reader (cfg+0x168 = 1) fills its own copy: stock wheel */
        for (int i = 0; i < 44; i++) ((float *)(cfg + 0xB8))[i] = have_tune ? tune[i] : -1.0f;
        cfg[0x168] = !have_parts;                  /* 1: stock parts, read from the database */
        cfg[0x169] = 1; cfg[0x16A] = 1; cfg[0x16B] = 1;
        *(int *)(cfg + 0x170) = 1; *(int *)(cfg + 0x178) = 1;
        if (getenv("ORACLE_CFG")) {   /* "b16c=1,i170=-1": override config bytes (b) or ints (i), for experiments */
            char buf[256]; snprintf(buf, sizeof buf, "%s", getenv("ORACLE_CFG"));
            for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
                unsigned off = (unsigned)strtoul(t + 1, NULL, 16); long v = strtol(strchr(t, '=') + 1, NULL, 0);
                if (t[0] == 'b') cfg[off] = (unsigned char)v; else *(int *)(cfg + off) = (int)v;
            }
        }
        unsigned char str[0x20] = {0}; *(uint64_t *)(str + 0x18) = 15;
        void *db = g_dbobj;
        ((void (*)(void *))AT(0x1412A9A10))(init);   /* CCarDynamicsInit constructor */
        ((initfn)AT(0x141056210))(init, &db, cfg, str, NULL, 0, 0, 0);
        if (getenv("ORACLE_DUMP")) {
            char fn[512]; snprintf(fn, sizeof fn, "%s/init_%s.bin", getenv("ORACLE_DUMP"), label);
            FILE *o = fopen(fn, "wb"); fwrite(init, 1, 0x38F0, o); fclose(o);
        }
        double laps[3] = {0};
        g_snap_id = id; g_snap_run = 0;
        double pi = ((pifn)AT(0x141046E00))(&in, init, 0.0, laps, NULL, NULL);
        printf("%s %d %.7f %.6f\n", label, id, pi, laps[0]);
        fflush(stdout);
        if (getenv("ORACLE_STATS")) {   /* the game's whole car-stats routine 0x141044DA0(out, init, 0, 0.0, 0, 0, 1):
                                           ratings, PI, then CAutomatedCarStats' own test drives (the Sim* columns) */
            static const struct { int off; const char *name; } cols[] = {
                {0x00, "SimPeakPower"}, {0x04, "SimPeakAngVel"}, {0x08, "SimPeakTorque"}, {0x0C, "SimPeakTorqueAngVel"},
                {0x10, "SimRedlineAngVel"}, {0x38, "SimTimeTo60MPH"}, {0x3C, "SimTimeTo100MPH"},
                {0x40, "SimTimeQuarterMile"}, {0x44, "SimSpeedQuarterMile"}, {0x48, "SimTopSpeed"},
                {0x4C, "SimBrakeDistance100MPH"}, {0x50, "SimBrakeDistance60MPH"}, {0x54, "SimLatGees60MPH"},
                {0x58, "SimLatGees120MPH"}, {0x5C, "PI"}, {0x60, "SpeedRating"}, {0x64, "AccelerationRating"},
                {0x68, "LaunchRating"}, {0x6C, "BrakingRating"}, {0x70, "HandlingRating"}};
            /* class limits: the routine looks the class up here; only the PI-to-class step uses them */
            static double classes[8][2] = {{100, 0}, {200, 0}, {300, 0}, {400, 0}, {500, 0}, {600, 0}, {700, 0}, {1e9, 0}};
            G(void *, 0x14365D6F0) = &in;
            G(void *, 0x14365D6E0) = classes;
            unsigned char *out = my_new(0x2000);
            ((void (*)(void *, void *, int, float, float, int, char))AT(0x141044DA0))(out, init, 0, 0.0f, 0.0f, 0, 1);
            printf("stats %s", label);
            for (size_t k = 0; k < sizeof cols / sizeof cols[0]; k++) printf(" %s=%.7g", cols[k].name, *(float *)(out + cols[k].off));
            printf("\n"); fflush(stdout);
        }
    }
    return 0;
}
