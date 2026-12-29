// SAPhotoClean v1.4 - mod AML (ARM64) untuk SA-MP Android
// Foto dari kamera in-game disimpan TANPA HUD, tombol, chat, textdraw, dan nametag.
//
// Cara kerja (tidak butuh offset libsamp.so):
//  1. Hook CWeapon::TakePhotograph  -> tandai "ada foto yang diminta".
//  2. Hook Render2dStuff (thread game) -> selama beberapa frame lapisan 2D tidak digambar
//                                      (HUD/widget/chat/textdraw hilang sebentar).
//  3. Hook OS_ScreenSwapBuffers (thread render, yang punya konteks GL) -> sebelum frame
//                                      ditampilkan, glReadPixels membaca gambar bersih.
//  4. Thread terpisah menyimpan JPG + memberi tahu MediaScanner agar muncul di Galeri.
//
// v1.2: pengambilan gambar dipindah ke thread render (di thread game tidak ada konteks GL,
//       itu penyebab ukuran 0x0 di v1.1).
// v1.3: area foto mengikuti viewport/surface yang sebenarnya (bukan ukuran layar, yang bisa
//       lebih besar sehingga ada tepi hitam/sampah); chat/tombol/textdraw SA-MP disembunyikan
//       dengan melewati panggilan gambar 2D selama jendela foto.

// v1.4: 64-bit; gambar dibaca di eglSwapBuffers dari framebuffer layar (FBO 0) seukuran
//       surface, sehingga timecyc dan efek mod grafis ikut terekam.

#include <mod/amlmod.h>
#include <android/log.h>
#include <GLES2/gl2.h>
#include <jni.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

MYMOD(net.example.saphotoclean, SAPhotoClean, 1.5.0, YourName)

static void LogF(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) LogF(__VA_ARGS__)

// ---------------------------------------------------------------- pengaturan
static const int kJpgQuality = 95;

// ---------------------------------------------------------------- state
static uintptr_t     pGTASA = 0;
static void*         hGTASA = nullptr;
static volatile bool g_photoPending = false;
static volatile int  g_msgState = 0;          // 1 = foto tersimpan, 2 = gagal
static JavaVM*       g_vm = nullptr;
static char          g_logPath[512] = { 0 };
static pthread_mutex_t g_logMtx = PTHREAD_MUTEX_INITIALIZER;
static int           g_takeCount = 0;
static bool          g_2dSeen = false;
static volatile bool g_eglSeen = false;       // hook eglSwapBuffers terbukti jalan
static volatile bool g_haveRenderThread = false;
static pthread_t     g_renderThread;

// sinkronisasi thread game <-> thread render
static volatile int  g_frame = 0;             // naik setiap Render2dStuff (thread game)
static volatile int  g_hideFrom = 0x7fffffff; // frame pertama jendela sembunyi
static volatile int  g_hideUntil = -1;        // frame terakhir yang 2D-nya disembunyikan
static volatile bool g_in2D = false;          // gerbang gambar 2D aktif (thread game)
static volatile int  g_skipped = 0;           // jumlah panggilan gambar 2D yang dilewati
static bool          g_endHookOK = false;     // RwCameraEndUpdate berhasil di-hook
static bool          g_imguiHooked = false;
static int           g_imguiTries = 0;

static inline bool InHideWindow() { return g_frame >= g_hideFrom && g_frame <= g_hideUntil; }
static inline bool Gate2D()       { return g_in2D && InHideWindow(); }
static volatile int  g_captureFrame = -1;     // ambil gambar setelah thread game mencapai frame ini
static volatile bool g_captureArmed = false;
static volatile bool* g_snapShotActive = nullptr;   // flag flash kamera GTA (opsional)

typedef int (*OSGetSize_t)();
static OSGetSize_t   g_GetW = nullptr;
static OSGetSize_t   g_GetH = nullptr;

typedef void (*SetMessage_t)(unsigned short*);
static SetMessage_t  g_SetMessage = nullptr;

struct PhotoJob { int w, h; unsigned char* rgba; };

// ---------------------------------------------------------------- util file
static void MkDirs(const char* path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* p = tmp + 1; *p; ++p)
    {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static bool GetPackageName(char* out, size_t n)
{
    FILE* f = fopen("/proc/self/cmdline", "r");
    if (!f) return false;
    size_t r = fread(out, 1, n - 1, f);
    fclose(f);
    out[r] = 0;
    return r > 0;
}

// ---------------------------------------------------------------- log
static void InitLog()
{
    char pkg[128];
    if (!GetPackageName(pkg, sizeof(pkg))) return;
    char dir[400];
    snprintf(dir, sizeof(dir), "/storage/emulated/0/Android/data/%s/files", pkg);
    MkDirs(dir);
    snprintf(g_logPath, sizeof(g_logPath), "%s/SAPhotoClean.log", dir);
    // utamakan folder Download agar mudah dibuka; kalau ditolak, pakai folder aplikasi
    const char* dl = "/storage/emulated/0/Download/SAPhotoClean.log";
    FILE* f = fopen(dl, "w");
    if (f) snprintf(g_logPath, sizeof(g_logPath), "%s", dl);
    else f = fopen(g_logPath, "w");           // kosongkan log lama
    if (f) { fprintf(f, "SAPhotoClean 1.5.0 | paket: %s\n", pkg); fclose(f); }
    else g_logPath[0] = 0;
}

static void LogF(const char* fmt, ...)
{
    char line[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "SAPhotoClean", "%s", line);
    if (!g_logPath[0]) return;

    pthread_mutex_lock(&g_logMtx);
    FILE* f = fopen(g_logPath, "a");
    if (f)
    {
        time_t t = time(nullptr); struct tm tmv; localtime_r(&t, &tmv);
        fprintf(f, "%02d:%02d:%02d %s\n", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, line);
        fclose(f);
    }
    pthread_mutex_unlock(&g_logMtx);
}

// ---------------------------------------------------------------- JNI
extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*)
{
    g_vm = vm;
    return JNI_VERSION_1_6;
}

typedef jint (*GetCreatedJavaVMs_t)(JavaVM**, jsize, jsize*);

static JavaVM* GetVM()
{
    if (g_vm) return g_vm;
    GetCreatedJavaVMs_t fn = (GetCreatedJavaVMs_t)dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
    if (!fn)
    {
        void* art = dlopen("libart.so", RTLD_NOW);
        if (art) fn = (GetCreatedJavaVMs_t)dlsym(art, "JNI_GetCreatedJavaVMs");
    }
    if (!fn) return nullptr;
    JavaVM* vm = nullptr; jsize n = 0;
    if (fn(&vm, 1, &n) == JNI_OK && n > 0) g_vm = vm;
    return g_vm;
}

// Supaya foto langsung muncul di aplikasi Galeri. Mengembalikan true kalau panggilan Java berhasil.
static bool ScanFile(const char* path)
{
    JavaVM* vm = GetVM();
    if (!vm) { LOG("scan: JavaVM tidak ditemukan"); return false; }

    JNIEnv* env = nullptr; bool attached = false;
    if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK)
    {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) { LOG("scan: gagal attach thread"); return false; }
        attached = true;
    }

    bool called = false;
    jclass at = env->FindClass("android/app/ActivityThread");
    jclass msc = env->FindClass("android/media/MediaScannerConnection");
    jclass strc = env->FindClass("java/lang/String");
    if (env->ExceptionCheck()) { env->ExceptionClear(); LOG("scan: FindClass gagal"); }
    else if (at && msc && strc)
    {
        jmethodID cur = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
        jmethodID scan = env->GetStaticMethodID(msc, "scanFile",
            "(Landroid/content/Context;[Ljava/lang/String;[Ljava/lang/String;"
            "Landroid/media/MediaScannerConnection$OnScanCompletedListener;)V");
        if (env->ExceptionCheck()) { env->ExceptionClear(); LOG("scan: method tidak ditemukan"); }
        else if (cur && scan)
        {
            jobject app = env->CallStaticObjectMethod(at, cur);
            if (env->ExceptionCheck()) { env->ExceptionClear(); LOG("scan: currentApplication melempar exception"); }
            else if (!app) { LOG("scan: currentApplication null"); }
            else
            {
                jobjectArray paths = env->NewObjectArray(1, strc, nullptr);
                jobjectArray mimes = env->NewObjectArray(1, strc, nullptr);
                env->SetObjectArrayElement(paths, 0, env->NewStringUTF(path));
                env->SetObjectArrayElement(mimes, 0, env->NewStringUTF("image/jpeg"));
                env->CallStaticVoidMethod(msc, scan, app, paths, mimes, (jobject)nullptr);
                if (env->ExceptionCheck()) { env->ExceptionClear(); LOG("scan: scanFile melempar exception"); }
                else called = true;
            }
        }
    }
    if (attached) vm->DetachCurrentThread();
    LOG("scan: %s", called ? "dipanggil" : "tidak berhasil");
    return called;
}

// ---------------------------------------------------------------- ukuran penuh
// Sisi pendek layar HP (piksel). 0 kalau gagal dibaca.
static int ScreenShortSide()
{
    JavaVM* vm = GetVM();
    if (!vm) return 0;
    JNIEnv* env = nullptr; bool attached = false;
    if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK)
    {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return 0;
        attached = true;
    }
    int result = 0;
    jclass res = env->FindClass("android/content/res/Resources");
    if (res && !env->ExceptionCheck())
    {
        jmethodID sys = env->GetStaticMethodID(res, "getSystem", "()Landroid/content/res/Resources;");
        jmethodID get = env->GetMethodID(res, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
        jobject r = (sys && get) ? env->CallStaticObjectMethod(res, sys) : nullptr;
        jobject dm = r ? env->CallObjectMethod(r, get) : nullptr;
        if (dm && !env->ExceptionCheck())
        {
            jclass c = env->GetObjectClass(dm);
            jfieldID fw = env->GetFieldID(c, "widthPixels", "I");
            jfieldID fh = env->GetFieldID(c, "heightPixels", "I");
            if (fw && fh)
            {
                int w = env->GetIntField(dm, fw), h = env->GetIntField(dm, fh);
                result = w < h ? w : h;
            }
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm->DetachCurrentThread();
    return result;
}

// Perbesar (bilinear) bila surface game lebih kecil dari layar, mis. resolusi 20%.
static void UpscaleToScreen(PhotoJob* j)
{
    const int target = ScreenShortSide();
    LOG("ukuran surface %dx%d, sisi pendek layar %d", j->w, j->h, target);
    if (j->h < 2 || j->w < 2 || target <= j->h || target > 4320) return;
    const int nh = target;
    const int nw = (int)((long long)j->w * nh / j->h);
    if (nw > 8192) return;
    unsigned char* out = (unsigned char*)malloc((size_t)nw * nh * 4);
    if (!out) return;
    for (int y = 0; y < nh; ++y)
    {
        float fy = (float)y * (j->h - 1) / (nh - 1);
        int y0 = (int)fy, y1 = y0 + 1 < j->h ? y0 + 1 : y0;
        float ty = fy - y0;
        for (int x = 0; x < nw; ++x)
        {
            float fx = (float)x * (j->w - 1) / (nw - 1);
            int x0 = (int)fx, x1 = x0 + 1 < j->w ? x0 + 1 : x0;
            float tx = fx - x0;
            for (int c = 0; c < 4; ++c)
            {
                float a = j->rgba[((size_t)y0 * j->w + x0) * 4 + c] * (1 - tx) + j->rgba[((size_t)y0 * j->w + x1) * 4 + c] * tx;
                float b = j->rgba[((size_t)y1 * j->w + x0) * 4 + c] * (1 - tx) + j->rgba[((size_t)y1 * j->w + x1) * 4 + c] * tx;
                out[((size_t)y * nw + x) * 4 + c] = (unsigned char)(a * (1 - ty) + b * ty + 0.5f);
            }
        }
    }
    free(j->rgba);
    j->rgba = out; j->w = nw; j->h = nh;
    LOG("diperbesar menjadi %dx%d", nw, nh);
}

// ---------------------------------------------------------------- simpan foto
static void* PhotoThread(void* arg)
{
    PhotoJob* j = (PhotoJob*)arg;

    // glReadPixels membaca dari kiri-BAWAH, jadi balik vertikal dulu.
    const size_t stride = (size_t)j->w * 4;
    unsigned char* tmp = (unsigned char*)malloc(stride);
    if (tmp)
    {
        for (int y = 0; y < j->h / 2; ++y)
        {
            unsigned char* a = j->rgba + (size_t)y * stride;
            unsigned char* b = j->rgba + (size_t)(j->h - 1 - y) * stride;
            memcpy(tmp, a, stride); memcpy(a, b, stride); memcpy(b, tmp, stride);
        }
        free(tmp);
    }

    UpscaleToScreen(j);

    // nama file unik berdasarkan waktu (sampai milidetik)
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv; localtime_r(&ts.tv_sec, &tmv);
    char fname[64];
    snprintf(fname, sizeof(fname), "gallery_%04d%02d%02d_%02d%02d%02d_%03ld.jpg",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000L);

    // urutan folder: Pictures (pasti dibaca Galeri) -> folder GTASA lama -> folder khusus aplikasi
    char appDir[400] = { 0 };
    char pkg[128];
    const char* dirs[3]; int nd = 0;
    dirs[nd++] = "/storage/emulated/0/Pictures/GTASA";
    dirs[nd++] = "/storage/emulated/0/GTASA/gallery";
    if (GetPackageName(pkg, sizeof(pkg)))
    {
        snprintf(appDir, sizeof(appDir), "/storage/emulated/0/Android/data/%s/files/gallery", pkg);
        dirs[nd++] = appDir;
    }

    char path[600] = { 0 };
    bool ok = false;
    for (int i = 0; i < nd && !ok; ++i)
    {
        MkDirs(dirs[i]);
        snprintf(path, sizeof(path), "%s/%s", dirs[i], fname);
        errno = 0;
        if (stbi_write_jpg(path, j->w, j->h, 4, j->rgba, kJpgQuality) != 0)
        {
            ok = true;
            struct stat st;
            long size = (stat(path, &st) == 0) ? (long)st.st_size : -1L;
            LOG("tulis OK: %s (%ld byte)", path, size);
        }
        else
        {
            LOG("tulis GAGAL: %s (errno=%d %s)", path, errno, strerror(errno));
        }
    }

    if (ok) ScanFile(path);
    g_msgState = ok ? 1 : 2;

    free(j->rgba);
    free(j);
    return nullptr;
}

// ---------------------------------------------------------------- ambil gambar
// Ukuran surface EGL yang sebenarnya (bisa lebih kecil dari OS_ScreenGetWidth/Height
// bila game memakai skala resolusi).
static bool QuerySurfaceSize(int* w, int* h)
{
    typedef void* (*GetDisplay_t)();
    typedef void* (*GetSurface_t)(int);
    typedef unsigned (*Query_t)(void*, void*, int, int*);
    static void* egl = dlopen("libEGL.so", RTLD_NOW);
    if (!egl) return false;
    GetDisplay_t gd = (GetDisplay_t)dlsym(egl, "eglGetCurrentDisplay");
    GetSurface_t gs = (GetSurface_t)dlsym(egl, "eglGetCurrentSurface");
    Query_t q = (Query_t)dlsym(egl, "eglQuerySurface");
    if (!gd || !gs || !q) return false;
    void* dpy = gd();
    void* surf = gs(0x3059);                   // EGL_DRAW
    if (!dpy || !surf) return false;
    int sw = 0, sh = 0;
    if (!q(dpy, surf, 0x3057, &sw) || !q(dpy, surf, 0x3056, &sh)) return false;   // EGL_WIDTH / EGL_HEIGHT
    if (sw <= 0 || sh <= 0) return false;
    *w = sw; *h = sh;
    return true;
}

// Dipanggil dari thread render (OS_ScreenSwapBuffers), tepat sebelum frame ditampilkan.
static void CaptureFrame()
{
    int osW = g_GetW ? g_GetW() : 0;
    int osH = g_GetH ? g_GetH() : 0;
    int sw = 0, sh = 0;
    const bool haveSurf = QuerySurfaceSize(&sw, &sh);

    GLint vp[4] = { -1, -1, -1, -1 };
    GLint fbo = -1;
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    LOG("capture: layar=%dx%d surface=%dx%d viewport=%d,%d %dx%d fbo=%d frame=%d hideUntil=%d dilewati=%d",
        osW, osH, sw, sh, vp[0], vp[1], vp[2], vp[3], fbo, (int)g_frame, (int)g_hideUntil, (int)g_skipped);

    if (vp[2] == -1 && fbo == -1) { LOG("capture: thread ini tidak punya konteks GL"); g_msgState = 2; return; }
    if (g_frame > g_hideUntil) LOG("capture: peringatan, UI mungkin sudah tampil lagi (render tertinggal)");

    // area baca = seluruh layar (FBO 0), sama dengan yang tampil di screenshot.
    // Viewport tidak dipakai karena efek grafis bisa meninggalkannya dalam ukuran kecil.
    int x = 0, y = 0;
    int w = haveSurf ? sw : osW;
    int h = haveSurf ? sh : osH;
    LOG("capture: area baca %d,%d %dx%d", x, y, w, h);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) { LOG("capture: ukuran tidak valid"); g_msgState = 2; return; }

    unsigned char* px = (unsigned char*)malloc((size_t)w * h * 4);
    if (!px) { g_msgState = 2; return; }

    for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {}   // buang error lama
    if (fbo != 0) glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum err = glGetError();
    if (fbo > 0) glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fbo);
    if (err != GL_NO_ERROR) { LOG("capture: glReadPixels gagal (0x%x)", (unsigned)err); free(px); g_msgState = 2; return; }

    PhotoJob* j = (PhotoJob*)malloc(sizeof(PhotoJob));
    if (!j) { free(px); g_msgState = 2; return; }
    j->w = w; j->h = h; j->rgba = px;

    pthread_attr_t attr; pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &attr, PhotoThread, j) != 0) { LOG("capture: gagal membuat thread"); free(px); free(j); g_msgState = 2; }
    pthread_attr_destroy(&attr);
}

static void ShowMessage(bool ok)
{
    if (!g_SetMessage) return;
    static unsigned short buf[48];
    const char* s = ok ? "FOTO TERSIMPAN" : "FOTO GAGAL DISIMPAN";
    int i = 0;
    for (; s[i] && i < 47; ++i) buf[i] = (unsigned short)s[i];
    buf[i] = 0;
    g_SetMessage(buf);
}

// ---------------------------------------------------------------- hook
// Hook "gerbang 2D": selama jendela foto, semua panggilan gambar 2D dilewati. Ini mencakup
// HUD GTA, chat, tombol client, textdraw, nametag, apa pun yang digambar lewat RenderWare 2D.
DECL_HOOK(int, RwIm2DRenderPrimitive, int a, void* b, int c)
{
    if (Gate2D()) { ++g_skipped; return 1; }
    return RwIm2DRenderPrimitive(a, b, c);
}
DECL_HOOK(int, RwIm2DRenderIndexedPrimitive, int a, void* b, int c, void* d, int e)
{
    if (Gate2D()) { ++g_skipped; return 1; }
    return RwIm2DRenderIndexedPrimitive(a, b, c, d, e);
}
DECL_HOOK(int, RwIm2DRenderLine, void* a, int b, int c, int d)
{
    if (Gate2D()) { ++g_skipped; return 1; }
    return RwIm2DRenderLine(a, b, c, d);
}
DECL_HOOK(int, RwIm2DRenderTriangle, void* a, int b, int c, int d, int e)
{
    if (Gate2D()) { ++g_skipped; return 1; }
    return RwIm2DRenderTriangle(a, b, c, d, e);
}
DECL_HOOK(void*, RwRasterRender, void* r, int x, int y)
{
    if (Gate2D()) { ++g_skipped; return r; }
    return RwRasterRender(r, x, y);
}
DECL_HOOK(void*, RwRasterRenderFast, void* r, int x, int y)
{
    if (Gate2D()) { ++g_skipped; return r; }
    return RwRasterRenderFast(r, x, y);
}
DECL_HOOK(void*, RwRasterRenderScaled, void* r, void* rect)
{
    if (Gate2D()) { ++g_skipped; return r; }
    return RwRasterRenderScaled(r, rect);
}
// Backend ImGui (chat/tombol client SA-MP). Hanya dipanggil untuk UI, jadi cukup pakai jendela foto.
DECL_HOOKv(ImGuiRenderDrawData, void* dd)
{
    if (InHideWindow()) { ++g_skipped; return; }
    ImGuiRenderDrawData(dd);
}
// Akhir frame di thread game: gerbang ditutup supaya filter warna frame berikutnya tidak ikut hilang.
DECL_HOOK(void*, RwCameraEndUpdate, void* cam)
{
    g_in2D = false;
    return RwCameraEndUpdate(cam);
}

static void TryHookImGui()
{
    if (g_imguiHooked || g_imguiTries >= 5) return;
    ++g_imguiTries;
    const char* sym = "_Z35ImGui_ImplRenderWare_RenderDrawDataP10ImDrawData";
    uintptr_t p = aml->GetSym(hGTASA, sym);
    const char* from = "libGTASA";
    if (!p)
    {
        void* hs = aml->GetLibHandle("libsamp.so");
        if (hs) { p = aml->GetSym(hs, sym); from = "libsamp"; }
    }
    if (!p) { p = (uintptr_t)dlsym(RTLD_DEFAULT, sym); from = "global"; }
    LOG("backend ImGui (%s): %p", from, (void*)p);
    if (p) { HOOK(ImGuiRenderDrawData, (void*)p); g_imguiHooked = true; }
}

// Argumen dibuat 3 buah: kalau ternyata fungsi aslinya static (2 argumen) maupun
// member (this + 2 argumen), semuanya diteruskan apa adanya dan tetap aman.
// Player lain juga memicu fungsi ini; hanya foto milik player lokal yang disimpan.
typedef void* (*FindPlayerPed_t)(int);
static FindPlayerPed_t g_FindPlayerPed = nullptr;

DECL_HOOK(uintptr_t, TakePhotograph, void* a, void* b, void* c)
{
    const uintptr_t result = TakePhotograph(a, b, c);
    // index 0 = player lokal (SA-MP memberi player lain index 1 ke atas)
    void* me = g_FindPlayerPed ? g_FindPlayerPed(0) : nullptr;
    // pemilik ada di a (fungsi static) atau b (fungsi member)
    if (!me || (a != me && b != me))
    {
        LOG("foto diabaikan (bukan milikku): a=%p b=%p aku=%p", a, b, me);
        return result;
    }
    ++g_takeCount;
    LOG("TakePhotograph dipanggil (ke-%d)", g_takeCount);
    TryHookImGui();                         // libsamp pasti sudah termuat saat sampai sini
    if (!g_captureArmed && g_frame > g_hideUntil) g_photoPending = true;
    return result;
}

// Thread game. Selama jendela foto, lapisan 2D asli dilewati dan gerbang 2D dibuka.
DECL_HOOKv(Render2dStuff)
{
    ++g_frame;
    if (!g_2dSeen) { g_2dSeen = true; LOG("Render2dStuff aktif (hook berjalan)"); }

    int ms = g_msgState;
    if (ms) { g_msgState = 0; ShowMessage(ms == 1); }

    if (g_photoPending)
    {
        g_photoPending = false;
        g_hideFrom = g_frame;
        g_hideUntil = g_frame + 29;         // 2D tetap tersembunyi sampai foto diambil
        g_captureFrame = g_frame + 25;      // tunggu flash putih (sekitar 20 frame) habis
        g_captureArmed = true;
        g_skipped = 0;
        LOG("foto diminta: 2D disembunyikan frame %d..%d (RwCameraEndUpdate hook=%d)",
            (int)g_frame, (int)g_hideUntil, (int)g_endHookOK);
    }

    if (InHideWindow())
    {
        if (g_snapShotActive) *g_snapShotActive = false;   // matikan flash
        g_in2D = g_endHookOK;               // tetap menyala sampai akhir frame (UI SA-MP digambar setelah ini)
        return;                             // lewati HUD/widget GTA
    }
    g_in2D = false;
    Render2dStuff();
}

// Thread render (pemilik konteks GL).
static void CaptureIfReady()
{
    if (g_captureArmed && g_frame >= g_captureFrame)
    {
        g_captureArmed = false;
        CaptureFrame();
    }
}

// Cadangan bila eglSwapBuffers tidak bisa di-hook; sekaligus mencatat thread render game.
DECL_HOOK(int, OS_ScreenSwapBuffers)
{
    g_renderThread = pthread_self();
    g_haveRenderThread = true;
    if (!g_eglSeen) CaptureIfReady();
    return OS_ScreenSwapBuffers();
}

// Titik terakhir sebelum gambar tampil: semua efek grafis sudah diterapkan.
// Swap dari thread lain (UI Android) diabaikan.
DECL_HOOK(unsigned int, eglSwapBuffers, void* dpy, void* surf)
{
    if (g_haveRenderThread && pthread_equal(pthread_self(), g_renderThread))
    {
        g_eglSeen = true;
        CaptureIfReady();
    }
    return eglSwapBuffers(dpy, surf);
}

// ---------------------------------------------------------------- entry
extern "C" void OnModLoad()
{
    InitLog();
    LOG("OnModLoad");

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) { LOG("libGTASA.so tidak ditemukan"); return; }

    uintptr_t symTake = aml->GetSym(hGTASA, "_ZN7CWeapon14TakePhotographEP7CEntityP7CVector");
    uintptr_t sym2d   = aml->GetSym(hGTASA, "_Z13Render2dStuffv");
    uintptr_t symSwap = aml->GetSym(hGTASA, "_Z20OS_ScreenSwapBuffersv");
    uintptr_t symW    = aml->GetSym(hGTASA, "_Z17OS_ScreenGetWidthv");
    uintptr_t symH    = aml->GetSym(hGTASA, "_Z18OS_ScreenGetHeightv");
    uintptr_t symMsg  = aml->GetSym(hGTASA, "_ZN4CHud10SetMessageEPt");
    LOG("simbol: TakePhotograph=%p Render2dStuff=%p SwapBuffers=%p GetWidth=%p GetHeight=%p SetMessage=%p",
        (void*)symTake, (void*)sym2d, (void*)symSwap, (void*)symW, (void*)symH, (void*)symMsg);
    if (!symTake || !sym2d || !symSwap) { LOG("simbol utama tidak ketemu, mod tidak aktif"); return; }

    g_GetW = (OSGetSize_t)symW;              // opsional: kalau null dipakai ukuran viewport
    g_GetH = (OSGetSize_t)symH;
    g_SetMessage = (SetMessage_t)symMsg;     // opsional: kalau null, pesan di layar dilewati

    g_FindPlayerPed = (FindPlayerPed_t)aml->GetSym(hGTASA, "_Z13FindPlayerPedi");
    LOG("FindPlayerPed=%p", (void*)g_FindPlayerPed);
    if (!g_FindPlayerPed) { LOG("FindPlayerPed tidak ketemu, mod tidak aktif"); return; }
    HOOK(TakePhotograph, (void*)symTake);
    HOOK(Render2dStuff,  (void*)sym2d);
    HOOK(OS_ScreenSwapBuffers, (void*)symSwap);

    void* hEGL = dlopen("libEGL.so", RTLD_NOW);
    void* symEGL = hEGL ? dlsym(hEGL, "eglSwapBuffers") : nullptr;
    LOG("eglSwapBuffers=%p", symEGL);
    if (symEGL) HOOK(eglSwapBuffers, symEGL);

    // hook opsional untuk menyembunyikan UI SA-MP; yang tidak ketemu dilewati
    uintptr_t sEnd = aml->GetSym(hGTASA, "_Z17RwCameraEndUpdateP8RwCamera");
    if (sEnd) { HOOK(RwCameraEndUpdate, (void*)sEnd); g_endHookOK = true; }
    LOG("RwCameraEndUpdate=%p", (void*)sEnd);

    g_snapShotActive = (volatile bool*)aml->GetSym(hGTASA, "_ZN10CSpecialFX15bSnapShotActiveE");
    LOG("flag flash=%p", (void*)g_snapShotActive);

    uintptr_t sym = 0;
    sym = aml->GetSym(hGTASA, "_Z21RwIm2DRenderPrimitive15RwPrimitiveTypeP14RwOpenGLVertexi");
    LOG("RwIm2DRenderPrimitive=%p", (void*)sym);
    if (sym) HOOK(RwIm2DRenderPrimitive, (void*)sym);

    sym = aml->GetSym(hGTASA, "_Z28RwIm2DRenderIndexedPrimitive15RwPrimitiveTypeP14RwOpenGLVertexiPti");
    LOG("RwIm2DRenderIndexedPrimitive=%p", (void*)sym);
    if (sym) HOOK(RwIm2DRenderIndexedPrimitive, (void*)sym);

    sym = aml->GetSym(hGTASA, "_Z16RwIm2DRenderLineP14RwOpenGLVertexiii");
    LOG("RwIm2DRenderLine=%p", (void*)sym);
    if (sym) HOOK(RwIm2DRenderLine, (void*)sym);

    sym = aml->GetSym(hGTASA, "_Z20RwIm2DRenderTriangleP14RwOpenGLVertexiiii");
    LOG("RwIm2DRenderTriangle=%p", (void*)sym);
    if (sym) HOOK(RwIm2DRenderTriangle, (void*)sym);

    sym = aml->GetSym(hGTASA, "_Z14RwRasterRenderP8RwRasterii");
    LOG("RwRasterRender=%p", (void*)sym);
    if (sym) HOOK(RwRasterRender, (void*)sym);

    sym = aml->GetSym(hGTASA, "_Z18RwRasterRenderFastP8RwRasterii");
    LOG("RwRasterRenderFast=%p", (void*)sym);
    if (sym) HOOK(RwRasterRenderFast, (void*)sym);

    sym = aml->GetSym(hGTASA, "_Z20RwRasterRenderScaledP8RwRasterP6RwRect");
    LOG("RwRasterRenderScaled=%p", (void*)sym);
    if (sym) HOOK(RwRasterRenderScaled, (void*)sym);
    TryHookImGui();
    LOG("siap");
}
