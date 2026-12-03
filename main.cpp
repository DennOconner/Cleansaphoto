// SAPhotoClean - mod AML (ARM 32-bit) untuk SA-MP Android
// Foto dari kamera in-game disimpan TANPA HUD, tombol, chat, textdraw, dan nametag.
//
// Cara kerja:
//  1. Hook CWeapon::TakePhotograph -> tandai "ada foto yang diminta".
//  2. Hook Render2dStuff           -> di frame berikutnya, SEBELUM lapisan 2D (HUD/chat/textdraw)
//                                     digambar, ukuran layar & scene 3D dibaca dengan aman.
//  3. Thread terpisah menyimpan JPG ke folder galeri + memberi tahu MediaScanner.

#include <mod/amlmod.h>
#include <android/log.h>
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <jni.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "SAPhotoClean", __VA_ARGS__)

MYMOD(com.sampmobilerp.saphotoclean, SAPhotoClean, 1.1.1, SAPhotoClean)

// ---------------------------------------------------------------- pengaturan
static const char* kGalleryDir = "/storage/emulated/0/GTASA/gallery";
static const int   kJpgQuality = 95;

// ---------------------------------------------------------------- state
static uintptr_t        pGTASA = 0;
static void*            hGTASA = nullptr;
static volatile bool    g_photoPending = false;
static JavaVM*          g_vm = nullptr;

struct PhotoJob { int w, h; unsigned char* rgba; };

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

// Supaya foto langsung muncul di aplikasi Galeri.
static void ScanFile(const char* path)
{
    JavaVM* vm = GetVM();
    if (!vm) { LOG("JavaVM tidak ditemukan, lewati MediaScanner"); return; }

    JNIEnv* env = nullptr; bool attached = false;
    if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK)
    {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }

    jclass at = env->FindClass("android/app/ActivityThread");
    jclass msc = env->FindClass("android/media/MediaScannerConnection");
    jclass strc = env->FindClass("java/lang/String");
    if (!env->ExceptionCheck() && at && msc && strc)
    {
        jmethodID cur = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
        jmethodID scan = env->GetStaticMethodID(msc, "scanFile",
            "(Landroid/content/Context;[Ljava/lang/String;[Ljava/lang/String;"
            "Landroid/media/MediaScannerConnection$OnScanCompletedListener;)V");
        if (!env->ExceptionCheck() && cur && scan)
        {
            jobject app = env->CallStaticObjectMethod(at, cur);
            if (!env->ExceptionCheck() && app)
            {
                jobjectArray paths = env->NewObjectArray(1, strc, nullptr);
                jobjectArray mimes = env->NewObjectArray(1, strc, nullptr);
                env->SetObjectArrayElement(paths, 0, env->NewStringUTF(path));
                env->SetObjectArrayElement(mimes, 0, env->NewStringUTF("image/jpeg"));
                env->CallStaticVoidMethod(msc, scan, app, paths, mimes, (jobject)nullptr);
            }
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm->DetachCurrentThread();
}

// ---------------------------------------------------------------- file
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

static bool WriteJpg(const char* dir, const char* fname, const PhotoJob* j, char* outPath, size_t outSz)
{
    MkDirs(dir);
    snprintf(outPath, outSz, "%s/%s", dir, fname);
    return stbi_write_jpg(outPath, j->w, j->h, 4, j->rgba, kJpgQuality) != 0;
}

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

    char path[600];
    bool ok = WriteJpg(kGalleryDir, fname, j, path, sizeof(path));
    if (!ok)
    {
        // cadangan: folder khusus aplikasi (selalu boleh ditulis)
        char pkg[128];
        char dir[400];
        if (GetPackageName(pkg, sizeof(pkg)))
        {
            snprintf(dir, sizeof(dir), "/storage/emulated/0/Android/data/%s/files/gallery", pkg);
            ok = WriteJpg(dir, fname, j, path, sizeof(path));
        }
    }

    if (ok) { LOG("foto disimpan: %s", path); ScanFile(path); }
    else    { LOG("gagal menyimpan foto"); }

    free(j->rgba);
    free(j);
    return nullptr;
}

// ---------------------------------------------------------------- ambil gambar
static bool GetSurfaceSize(int* outW, int* outH)
{
    EGLDisplay dpy = eglGetCurrentDisplay();
    EGLSurface surf = eglGetCurrentSurface(EGL_DRAW);
    if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) return false;

    EGLint w = 0, h = 0;
    if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &w) ||
        !eglQuerySurface(dpy, surf, EGL_HEIGHT, &h))
    {
        return false;
    }
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;

    *outW = (int)w;
    *outH = (int)h;
    return true;
}

static void CapturePhoto()
{
    GLint vp[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_VIEWPORT, vp);
    int x = vp[0], y = vp[1], w = vp[2], h = vp[3];

    if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
    {
        int sw = 0, sh = 0;
        if (!GetSurfaceSize(&sw, &
