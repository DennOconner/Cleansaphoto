// ---------------------------------------------------------------- ambil gambar
static bool GetCurrentEGLSize(int* outW, int* outH)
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
        if (!GetCurrentEGLSize(&sw, &sh))
        {
            LOG("viewport & EGL surface tidak valid saat capture: %dx%d", w, h);
            return;
        }
        x = 0;
        y = 0;
        w = sw;
        h = sh;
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

    HOOK(TakePhotograph, (void*)symTake);
    HOOK(Render2dStuff,  (void*)sym2d);
    LOG("siap (1.1.4)");
}
