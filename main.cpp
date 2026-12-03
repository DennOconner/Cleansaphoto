// SAPhotoClean v1.1 - mod AML (ARM 32-bit) untuk SA-MP Android
// Foto dari kamera in-game disimpan TANPA HUD, tombol, chat, textdraw, dan nametag.
//
// Cara kerja (tidak butuh offset libsamp.so):
//  1. Hook CWeapon::TakePhotograph  -> tandai "ada foto yang diminta".
//  2. Hook Render2dStuff            -> di frame berikutnya, SEBELUM lapisan 2D (HUD/chat/textdraw)
//                                      digambar, scene 3D dibaca dengan glReadPixels.
//  3. Thread terpisah menyimpan JPG + memberi tahu MediaScanner agar muncul di Galeri.
//
// v1.1: ada file log (Android/data/<paket>/files/SAPhotoClean.log) dan pesan di layar
//       "FOTO TERSIMPAN" / "FOTO GAGAL DISIMPAN" untuk memudahkan diagnosa.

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

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

MYMOD(net.example.saphotoclean, SAPhotoClean, 1.1.0, YourName)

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
    FILE* f = fopen(g_logPath, "w");          // kosongkan log lama
    if (f) { fprintf(f, "SAPhotoClean 1.1.0 | paket: %s\n", pkg); fclose(f); }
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
static void CapturePhoto()
{
    GLint vp[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_VIEWPORT, vp);
    const int w = vp[2], h = vp[3];
    LOG("capture: viewport %d,%d %dx%d", vp[0], vp[1], w, h);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) { LOG("capture: viewport tidak valid"); g_msgState = 2; return; }

    unsigned char* px = (unsigned char*)malloc((size_t)w * h * 4);
    if (!px) { g_msgState = 2; return; }

    for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {}   // buang error lama
    glReadPixels(vp[0], vp[1], w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum err = glGetError();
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
// Argumen dibuat 3 buah: kalau ternyata fungsi aslinya static (2 argumen) maupun
// member (this + 2 argumen), semuanya diteruskan apa adanya dan tetap aman.
DECL_HOOKv(TakePhotograph, void* a, void* b, void* c)
{
    TakePhotograph(a, b, c);
    ++g_takeCount;
    LOG("TakePhotograph dipanggil (ke-%d)", g_takeCount);
    g_photoPending = true;
}

DECL_HOOKv(Render2dStuff)
{
    if (!g_2dSeen) { g_2dSeen = true; LOG("Render2dStuff aktif (hook berjalan)"); }

    int ms = g_msgState;
    if (ms) { g_msgState = 0; ShowMessage(ms == 1); }

    if (g_photoPending)
    {
        g_photoPending = false;
        CapturePhoto();          // scene 3D sudah selesai, HUD/chat/textdraw belum digambar
    }
    Render2dStuff();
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
    uintptr_t symMsg  = aml->GetSym(hGTASA, "_ZN4CHud10SetMessageEPt");
    LOG("simbol: TakePhotograph=%p Render2dStuff=%p SetMessage=%p",
        (void*)symTake, (void*)sym2d, (void*)symMsg);
    if (!symTake || !sym2d) { LOG("simbol utama tidak ketemu, mod tidak aktif"); return; }

    g_SetMessage = (SetMessage_t)symMsg;     // opsional: kalau null, pesan di layar dilewati

    HOOK(TakePhotograph, (void*)symTake);
    HOOK(Render2dStuff,  (void*)sym2d);
    LOG("siap");
}
