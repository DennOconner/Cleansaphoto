// SAPhotoClean - mod AML (ARM 32-bit) untuk SA-MP Android
// Foto dari kamera in-game disimpan TANPA HUD, tombol, chat, textdraw, dan nametag.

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

MYMOD(com.sampmobilerp.saphotoclean, SAPhotoClean, 1.1.3, SAPhotoClean)

// ---------------------------------------------------------------- pengaturan
static const char* kGalleryDir = "/storage/emulated/0/GTASA/gallery";
static const int   kJpgQuality = 95;

// ---------------------------------------------------------------- state
static uintptr_t        pGTASA = 0;
static void*            hGTASA = nullptr;
static volatile bool    g_photoPending = false;
static volatile int     g_lastW = 0;
static volatile int     g_lastH = 0;
static JavaVM*          g_vm = nullptr;

typedef EGLBoolean (*eglSwapBuffers_t)(EGLDisplay, EGLSurface);
static eglSwapBuffers_t g_origSwapBuffers = nullptr;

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
static void UpdateSizeFromEGL(EGLDisplay dpy, EGLSurface surf)
{
    if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) return;
    EGLint w = 0, h = 0;
    if (eglQuerySurface(dpy, surf, EGL_WIDTH, &w) &&
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &h))
    {
        if (w > 0 && h > 0 && w <= 8192 && h <= 8192)
        {
            g_lastW = (int)w;
            g_lastH = (int)h;
        }
    }
}

static void CapturePhoto()
{
    GLint vp[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_VIEWPORT, vp);
    int x = vp[0], y = vp[1], w = vp[2], h = vp[3];

    if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
    {
        UpdateSizeFromEGL(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW));
        if (g_lastW <= 0 || g_lastH <= 0)
        {
            LOG("ukuran layar belum tersedia (w=%d, h=%d)", g_lastW, g_lastH);
            return;
        }
        x = 0;
        y = 0;
        w = g_lastW;
        h = g_lastH;
        glViewport(x, y, w, h);
    }

    unsigned char* px = (unsigned char*)malloc((size_t)w * h * 4);
    if (!px) return;

    while (glGetError() != GL_NO_ERROR) {}
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum err = glGetError();
    if (err != GL_NO_ERROR)
    {
        LOG("glReadPixels gagal (GL error: 0x%x, ukuran: %dx%d)", err, w, h);
        free(px);
        return;
    }

    PhotoJob* j = (PhotoJob*)malloc(sizeof(PhotoJob));
    if (!j) { free(px); return; }
    j->w = w; j->h = h; j->rgba = px;

    pthread_attr_t attr; pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &attr, PhotoThread, j) != 0) { free(px); free(j); }
    pthread_attr_destroy(&attr);
}

// ---------------------------------------------------------------- hook
DECL_HOOK(EGLBoolean, EglSwapBuffersHook, EGLDisplay dpy, EGLSurface surf)
{
    UpdateSizeFromEGL(dpy, surf);
    if (g_origSwapBuffers) return g_origSwapBuffers(dpy, surf);
    return EglSwapBuffersHook(dpy, surf);
}

DECL_HOOKv(TakePhotograph, void* a, void* b, void* c)
{
    TakePhotograph(a, b, c);
    g_photoPending = true;
}

DECL_HOOKv(Render2dStuff)
{
    if (g_photoPending)
    {
        g_photoPending = false;
        CapturePhoto();
    }
    Render2dStuff();
}

// ---------------------------------------------------------------- entry
extern "C" void OnModLoad()
{
    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) { LOG("libGTASA.so tidak ditemukan"); return; }

    uintptr_t symTake = aml->GetSym(hGTASA, "_ZN7CWeapon14TakePhotographEP7CEntityP7CVector");
    uintptr_t sym2d   = aml->GetSym(hGTASA, "_Z13Render2dStuffv");
    if (!symTake || !sym2d)
    {
        LOG("simbol tidak ketemu (TakePhotograph=%p, Render2dStuff=%p), mod tidak aktif", (void*)symTake, (void*)sym2d);
        return;
    }

    void* symSwap = dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    if (!symSwap)
    {
        void* eglLib = dlopen("libEGL.so", RTLD_NOW);
        if (eglLib) symSwap = dlsym(eglLib, "eglSwapBuffers");
    }
    if (symSwap)
    {
        g_origSwapBuffers = (eglSwapBuffers_t)symSwap;
        HOOK(EglSwapBuffersHook, symSwap);
    }

    HOOK(TakePhotograph, (void*)symTake);
    HOOK(Render2dStuff,  (void*)sym2d);
    LOG("siap (1.1.3)");
}
