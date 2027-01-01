#include <backend.h>log
#include "android_backend.h"
#include <core.h>
#include <gui/gui.h>
#include "imgui.h"
#include "imgui_impl_android.h"
#include "imgui_impl_opengl3.h"
#include <android/log.h>
#include <android_native_app_glue.h>
#include <android/asset_manager.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <gui/icons.h>
#include <gui/screenshot.h>
#include <gui/style.h>
#include <gui/menus/theme.h>
#include <filesystem>
#include <math.h> // sqrtf for the pinch

// Credit to the ImGui android OpenGL3 example for a lot of this code!

namespace backend {
    struct android_app* app = NULL;
    EGLDisplay _EglDisplay = EGL_NO_DISPLAY;
    EGLSurface _EglSurface = EGL_NO_SURFACE;
    EGLContext _EglContext = EGL_NO_CONTEXT;
    bool _Initialized = false;
    char _LogTag[] = "SDR++";
    bool initialized = false;
    bool pauseRendering = false;
    bool exited = false;
    std::string clipboardCache; // [FEATURE] text returned to ImGui by the clipboard hook

    // Forward declaration
    bool setClipboardText(const char* text);
    bool getClipboardText(std::string& out);
    int ShowSoftKeyboardInput();
    int PollUnicodeChars();

    void doPartialInit() {
        std::string root = (std::string)core::args["root"];
        backend::init();
        style::loadFonts(root + "/res"); // TODO: Don't hardcode, use config
        icons::load(root + "/res");
        thememenu::applyTheme();
        ImGui::GetStyle().ScaleAllSizes(style::uiScale);
        gui::mainWindow.setFirstMenuRender();
    }

    void handleAppCmd(struct android_app* app, int32_t appCmd) {
        switch (appCmd) {
        case APP_CMD_SAVE_STATE:
            flog::warn("APP_CMD_SAVE_STATE");
            break;
        case APP_CMD_INIT_WINDOW:
            flog::warn("APP_CMD_INIT_WINDOW");
            if (pauseRendering && !exited) {
                doPartialInit();
                pauseRendering = false;
            }
            exited = false;
            break;
        case APP_CMD_TERM_WINDOW:
            flog::warn("APP_CMD_TERM_WINDOW");
            pauseRendering = true;
            backend::end();
            break;
        case APP_CMD_GAINED_FOCUS:
            flog::warn("APP_CMD_GAINED_FOCUS");
            break;
        case APP_CMD_LOST_FOCUS:
            flog::warn("APP_CMD_LOST_FOCUS");
            break;
        }
    }

    // [FEATURE] Two fingers (ImGui only knows one): distance and midpoint, for pinch zooming
    static bool pinchDown = false;
    static float pinchDist = 0.0f, pinchMidX = 0.0f, pinchMidY = 0.0f;

    bool getPinch(float& dist, float& midX, float& midY) {
        dist = pinchDist;
        midX = pinchMidX;
        midY = pinchMidY;
        return pinchDown;
    }

    int32_t handleInputEvent(struct android_app* app, AInputEvent* inputEvent) {
        if (AInputEvent_getType(inputEvent) == AINPUT_EVENT_TYPE_MOTION) {
            const int32_t action = AMotionEvent_getAction(inputEvent) & AMOTION_EVENT_ACTION_MASK;
            const size_t fingers = AMotionEvent_getPointerCount(inputEvent);
            if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_CANCEL || (action == AMOTION_EVENT_ACTION_POINTER_UP && fingers <= 2)) {
                pinchDown = false;
            }
            else if (fingers >= 2) {
                const float x0 = AMotionEvent_getX(inputEvent, 0), y0 = AMotionEvent_getY(inputEvent, 0);
                const float x1 = AMotionEvent_getX(inputEvent, 1), y1 = AMotionEvent_getY(inputEvent, 1);
                pinchDist = sqrtf(((x1 - x0) * (x1 - x0)) + ((y1 - y0) * (y1 - y0)));
                pinchMidX = (x0 + x1) / 2.0f;
                pinchMidY = (y0 + y1) / 2.0f;
                pinchDown = true;
            }
        }
        return ImGui_ImplAndroid_HandleInputEvent(inputEvent);
    }

    int aquireWindow() {
        while (!app->window) {
            flog::warn("Waiting on the shitty window thing"); std::this_thread::sleep_for(std::chrono::milliseconds(30));
            int out_events;
            struct android_poll_source* out_data;

            while (ALooper_pollAll(0, NULL, &out_events, (void**)&out_data) >= 0) {
                // Process one event
                if (out_data != NULL) { out_data->process(app, out_data); }

                // Exit the app by returning from within the infinite loop
                if (app->destroyRequested != 0) {
                    return -1;
                }
            }
        }
        ANativeWindow_acquire(app->window);
        return 0;
    }

    int init(std::string resDir) {
        flog::warn("Backend init");

        // Get window
        aquireWindow();

        // EGL Init
        {
            _EglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            if (_EglDisplay == EGL_NO_DISPLAY)
                __android_log_print(ANDROID_LOG_ERROR, _LogTag, "%s", "eglGetDisplay(EGL_DEFAULT_DISPLAY) returned EGL_NO_DISPLAY");

            if (eglInitialize(_EglDisplay, 0, 0) != EGL_TRUE)
                __android_log_print(ANDROID_LOG_ERROR, _LogTag, "%s", "eglInitialize() returned with an error");

            const EGLint egl_attributes[] = { EGL_BLUE_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE };
            EGLint num_configs = 0;
            if (eglChooseConfig(_EglDisplay, egl_attributes, nullptr, 0, &num_configs) != EGL_TRUE)
                __android_log_print(ANDROID_LOG_ERROR, _LogTag, "%s", "eglChooseConfig() returned with an error");
            if (num_configs == 0)
                __android_log_print(ANDROID_LOG_ERROR, _LogTag, "%s", "eglChooseConfig() returned 0 matching config");

            // Get the first matching config
            EGLConfig egl_config;
            eglChooseConfig(_EglDisplay, egl_attributes, &egl_config, 1, &num_configs);
            EGLint egl_format;
            eglGetConfigAttrib(_EglDisplay, egl_config, EGL_NATIVE_VISUAL_ID, &egl_format);
            ANativeWindow_setBuffersGeometry(app->window, 0, 0, egl_format);

            const EGLint egl_context_attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
            _EglContext = eglCreateContext(_EglDisplay, egl_config, EGL_NO_CONTEXT, egl_context_attributes);

            if (_EglContext == EGL_NO_CONTEXT)
                __android_log_print(ANDROID_LOG_ERROR, _LogTag, "%s", "eglCreateContext() returned EGL_NO_CONTEXT");

            _EglSurface = eglCreateWindowSurface(_EglDisplay, egl_config, app->window, NULL);
            eglMakeCurrent(_EglDisplay, _EglSurface, _EglSurface, _EglContext);
        }

        // Setup Dear ImGui context
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        (void)io;

        // [FEATURE] Copy / paste through the real Android clipboard (it used to stay inside the app)
        io.SetClipboardTextFn = [](void*, const char* text) {
            clipboardCache = (text != NULL) ? text : "";
            backend::setClipboardText(clipboardCache.c_str());
        };
        io.GetClipboardTextFn = [](void*) -> const char* {
            std::string t;
            if (backend::getClipboardText(t)) { clipboardCache = t; }
            return clipboardCache.c_str();
        };

        // Disable loading/saving of .ini file from disk.
        // FIXME: Consider using LoadIniSettingsFromMemory() / SaveIniSettingsToMemory() to save in appropriate location for Android.
        io.IniFilename = NULL;

        // Setup Platform/Renderer backends
        ImGui_ImplAndroid_Init(app->window);
        ImGui_ImplOpenGL3_Init("#version 300 es");

        return 0;
    }

    void beginFrame() {
        // Start the Dear ImGui frame
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplAndroid_NewFrame();
        ImGui::NewFrame();
    }

    void render(bool vsync) {
        // Rendering
        ImGui::Render();
        auto dSize = ImGui::GetIO().DisplaySize;
        glViewport(0, 0, dSize.x, dSize.y);
        glClearColor(gui::themeManager.clearColor.x, gui::themeManager.clearColor.y, gui::themeManager.clearColor.z, gui::themeManager.clearColor.w);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        screenshot::afterRender((int)dSize.x, (int)dSize.y); // [FEATURE]
        eglSwapBuffers(_EglDisplay, _EglSurface);
    }

    // No screen pos to detect
    void getMouseScreenPos(double& x, double& y) { x = 0; y = 0; }
    void setMouseScreenPos(double x, double y) {}

    int renderLoop() {
        while (true) {
            int out_events;
            struct android_poll_source* out_data;

            while (ALooper_pollAll(0, NULL, &out_events, (void**)&out_data) >= 0) {
                // Process one event
                if (out_data != NULL) { out_data->process(app, out_data); }

                // Exit the app by returning from within the infinite loop
                if (app->destroyRequested != 0) {
                    flog::warn("ASKED TO EXIT");
                    exited = true;

                    // Stop SDR
                    gui::mainWindow.setPlayState(false);
                    return 0;
                }
            }

            // [FIX] This was a busy loop (100% of a core) while there was no display
            if (_EglDisplay == EGL_NO_DISPLAY) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }

            if (!pauseRendering) {
                // Initiate a new frame
                ImGuiIO& io = ImGui::GetIO();
                auto dsize = io.DisplaySize;

                // Poll Unicode characters via JNI
                // [FIX] This JNI call was made every frame. It is only needed while a text field wants input
                // (and rarely otherwise, to drain the queue).
                static int unicodeFrame = 0;
                if (io.WantTextInput || (++unicodeFrame % 30) == 0) {
                    PollUnicodeChars();
                }

                // Open on-screen (soft) input if requested by Dear ImGui
                static bool WantTextInputLast = false;
                if (io.WantTextInput && !WantTextInputLast)
                ShowSoftKeyboardInput();
                WantTextInputLast = io.WantTextInput;

                // Render
                beginFrame();
                
                if (dsize.x > 0 && dsize.y > 0) {
                    ImGui::SetNextWindowPos(ImVec2(0, 0));
                    ImGui::SetNextWindowSize(ImVec2(dsize.x, dsize.y));
                    gui::mainWindow.draw();
                }
                render();
            }
            else {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        }

        return 0;
    }

    int end() {
        // Cleanup
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplAndroid_Shutdown();
        ImGui::DestroyContext();

        // Destroy all
        if (_EglDisplay != EGL_NO_DISPLAY) {
            eglMakeCurrent(_EglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (_EglContext != EGL_NO_CONTEXT) { eglDestroyContext(_EglDisplay, _EglContext); }
            if (_EglSurface != EGL_NO_SURFACE) { eglDestroySurface(_EglDisplay, _EglSurface); }
            eglTerminate(_EglDisplay);
        }

        _EglDisplay = EGL_NO_DISPLAY;
        _EglContext = EGL_NO_CONTEXT;
        _EglSurface = EGL_NO_SURFACE;

        if (app->window) { ANativeWindow_release(app->window); }

        return 0;
    }

    int ShowSoftKeyboardInput() {
        JavaVM* java_vm = app->activity->vm;
        JNIEnv* java_env = NULL;

        jint jni_return = java_vm->GetEnv((void**)&java_env, JNI_VERSION_1_6);
        if (jni_return == JNI_ERR)
            return -1;

        jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
        if (jni_return != JNI_OK)
            return -2;

        jclass native_activity_clazz = java_env->GetObjectClass(app->activity->clazz);
        if (native_activity_clazz == NULL)
            return -3;

        jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "showSoftInput", "()V");
        if (method_id == NULL)
            return -4;

        java_env->CallVoidMethod(app->activity->clazz, method_id);

        jni_return = java_vm->DetachCurrentThread();
        if (jni_return != JNI_OK)
            return -5;

        return 0;
    }

    int getDeviceFD(int& vid, int& pid, const std::vector<DevVIDPID>& allowedVidPids) {
        JavaVM* java_vm = app->activity->vm;
        JNIEnv* java_env = NULL;

        jint jni_return = java_vm->GetEnv((void**)&java_env, JNI_VERSION_1_6);
        if (jni_return == JNI_ERR)
            return -1;

        jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
        if (jni_return != JNI_OK)
            return -1;

        jclass native_activity_clazz = java_env->GetObjectClass(app->activity->clazz);
        if (native_activity_clazz == NULL)
            return -1;

        jfieldID fd_field_id = java_env->GetFieldID(native_activity_clazz, "SDR_FD", "I");
        jfieldID vid_field_id = java_env->GetFieldID(native_activity_clazz, "SDR_VID", "I");
        jfieldID pid_field_id = java_env->GetFieldID(native_activity_clazz, "SDR_PID", "I");
        
        if (!vid_field_id || !vid_field_id || !pid_field_id)
            return -1;

        int fd = java_env->GetIntField(app->activity->clazz, fd_field_id);
        vid = java_env->GetIntField(app->activity->clazz, vid_field_id);
        pid = java_env->GetIntField(app->activity->clazz, pid_field_id);

        jni_return = java_vm->DetachCurrentThread();
        if (jni_return != JNI_OK)
            return -1;

        // If no vid/pid was given, just return successfully
        if (allowedVidPids.empty()) {
            return fd;
        }

        // Otherwise, check that the vid/pid combo is allowed
        for (auto const& vp : allowedVidPids) {
            if (vp.vid != vid || vp.pid != pid) { continue; }
            return fd;
        }

        return -1;
    }

    // Unfortunately, the native KeyEvent implementation has no getUnicodeChar() function.
    // Therefore, we implement the processing of KeyEvents in MainActivity.kt and poll
    // the resulting Unicode characters here via JNI and send them to Dear ImGui.
    int PollUnicodeChars() {
        JavaVM* java_vm = app->activity->vm;
        JNIEnv* java_env = NULL;

        jint jni_return = java_vm->GetEnv((void**)&java_env, JNI_VERSION_1_6);
        if (jni_return == JNI_ERR)
            return -1;

        jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
        if (jni_return != JNI_OK)
            return -2;

        jclass native_activity_clazz = java_env->GetObjectClass(app->activity->clazz);
        if (native_activity_clazz == NULL)
            return -3;

        jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "pollUnicodeChar", "()I");
        if (method_id == NULL)
            return -4;

        // Send the actual characters to Dear ImGui
        ImGuiIO& io = ImGui::GetIO();
        jint unicode_character;
        while ((unicode_character = java_env->CallIntMethod(app->activity->clazz, method_id)) != 0)
            io.AddInputCharacter(unicode_character);

        jni_return = java_vm->DetachCurrentThread();
        if (jni_return != JNI_OK)
            return -5;

        return 0;
    }

    // [FEATURE] ---- JNI helpers: clipboard and share sheet ----
    namespace {
        struct JniScope {
            JavaVM* vm = NULL;
            JNIEnv* env = NULL;
            bool attached = false;
            JniScope() {
                vm = app->activity->vm;
                if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_OK) { return; } // this thread is already attached: leave it so
                if (vm->AttachCurrentThread(&env, NULL) == JNI_OK) { attached = true; }
                else { env = NULL; }
            }
            ~JniScope() {
                if (attached) { vm->DetachCurrentThread(); }
            }
        };

        bool jniOk(JNIEnv* env) {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return false;
            }
            return true;
        }

        // NewStringUTF wants valid (modified) UTF-8: keep ASCII and valid 2/3-byte sequences, replace everything else
        std::string jniSafe(const std::string& s, size_t maxLen) {
            std::string r;
            const size_t start = (s.size() > maxLen) ? (s.size() - maxLen) : 0;
            for (size_t i = start; i < s.size(); i++) {
                const unsigned char c = (unsigned char)s[i];
                if (c == 9 || c == 10 || (c >= 32 && c < 127)) { r += (char)c; }
                else if (c >= 0xC2 && c <= 0xDF && i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) {
                    r += (char)c;
                    r += s[++i];
                }
                else if (c >= 0xE0 && c <= 0xEF && i + 2 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80 && ((unsigned char)s[i + 2] & 0xC0) == 0x80) {
                    r += (char)c;
                    r += s[++i];
                    r += s[++i];
                }
                else { r += '?'; }
            }
            return r;
        }

        // ClipboardManager of the activity (local reference), NULL on failure
        jobject getClipboardManager(JNIEnv* env) {
            jobject activity = app->activity->clazz;
            jclass ctxCls = env->FindClass("android/content/Context");
            if (ctxCls == NULL || !jniOk(env)) { return NULL; }
            jfieldID fid = env->GetStaticFieldID(ctxCls, "CLIPBOARD_SERVICE", "Ljava/lang/String;");
            if (fid == NULL || !jniOk(env)) { return NULL; }
            jobject svcName = env->GetStaticObjectField(ctxCls, fid);
            jclass actCls = env->GetObjectClass(activity);
            jmethodID getSS = env->GetMethodID(actCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
            if (getSS == NULL || !jniOk(env)) { return NULL; }
            jobject cm = env->CallObjectMethod(activity, getSS, svcName);
            if (!jniOk(env)) { return NULL; }
            return cm;
        }
    }

    // [FEATURE] ---- microphones: calls into MainActivity ----
    std::string listAudioInputs() {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return ""; }
        jobject activity = app->activity->clazz;
        jmethodID m = env->GetMethodID(env->GetObjectClass(activity), "listAudioInputs", "()Ljava/lang/String;");
        if (!jniOk(env) || m == NULL) { return ""; }
        jstring s = (jstring)env->CallObjectMethod(activity, m);
        if (!jniOk(env) || s == NULL) { return ""; }
        const char* c = env->GetStringUTFChars(s, NULL);
        std::string r = (c != NULL) ? c : "";
        if (c != NULL) { env->ReleaseStringUTFChars(s, c); }
        return r;
    }

    bool ensureMicPermission() {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return false; }
        jobject activity = app->activity->clazz;
        jmethodID m = env->GetMethodID(env->GetObjectClass(activity), "requestMicPermission", "()Z");
        if (!jniOk(env) || m == NULL) { return false; }
        const jboolean ok = env->CallBooleanMethod(activity, m);
        return jniOk(env) && ok == JNI_TRUE;
    }

    void setBluetoothSco(bool on) {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return; }
        jobject activity = app->activity->clazz;
        jmethodID m = env->GetMethodID(env->GetObjectClass(activity), "setBluetoothMic", "(Z)V");
        if (!jniOk(env) || m == NULL) { return; }
        env->CallVoidMethod(activity, m, on ? JNI_TRUE : JNI_FALSE);
        jniOk(env);
    }

    // [FEATURE] puts a picture into the phone's Pictures folder
    std::string savePicture(const std::string& path) {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return ""; }
        jobject activity = app->activity->clazz;
        jmethodID m = env->GetMethodID(env->GetObjectClass(activity), "savePicture", "(Ljava/lang/String;)Ljava/lang/String;");
        if (!jniOk(env) || m == NULL) { return ""; }
        jstring in = env->NewStringUTF(path.c_str());
        jstring out = (jstring)env->CallObjectMethod(activity, m, in);
        if (!jniOk(env) || out == NULL) { return ""; }
        const char* c = env->GetStringUTFChars(out, NULL);
        std::string r = (c != NULL) ? c : "";
        if (c != NULL) { env->ReleaseStringUTFChars(out, c); }
        return r;
    }

    bool setClipboardText(const char* text) {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return false; }
        jobject cm = getClipboardManager(env);
        if (cm == NULL) { return false; }
        jclass clipCls = env->FindClass("android/content/ClipData");
        if (clipCls == NULL || !jniOk(env)) { return false; }
        jmethodID newPlain = env->GetStaticMethodID(clipCls, "newPlainText", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;");
        if (newPlain == NULL || !jniOk(env)) { return false; }
        const std::string safe = jniSafe(text != NULL ? text : "", 400000);
        jstring label = env->NewStringUTF("SDR++");
        jstring jtext = env->NewStringUTF(safe.c_str());
        jobject clip = env->CallStaticObjectMethod(clipCls, newPlain, label, jtext);
        if (clip == NULL || !jniOk(env)) { return false; }
        jclass cmCls = env->GetObjectClass(cm);
        jmethodID setPrimary = env->GetMethodID(cmCls, "setPrimaryClip", "(Landroid/content/ClipData;)V");
        if (setPrimary == NULL || !jniOk(env)) { return false; }
        env->CallVoidMethod(cm, setPrimary, clip);
        return jniOk(env);
    }

    bool getClipboardText(std::string& out) {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return false; }
        jobject cm = getClipboardManager(env);
        if (cm == NULL) { return false; }
        jclass cmCls = env->GetObjectClass(cm);
        jmethodID getClip = env->GetMethodID(cmCls, "getPrimaryClip", "()Landroid/content/ClipData;");
        if (getClip == NULL || !jniOk(env)) { return false; }
        jobject clip = env->CallObjectMethod(cm, getClip);
        if (clip == NULL || !jniOk(env)) { return false; }
        jclass clipCls = env->GetObjectClass(clip);
        jmethodID getCount = env->GetMethodID(clipCls, "getItemCount", "()I");
        jmethodID getItem = env->GetMethodID(clipCls, "getItemAt", "(I)Landroid/content/ClipData$Item;");
        if (getCount == NULL || getItem == NULL || !jniOk(env)) { return false; }
        if (env->CallIntMethod(clip, getCount) < 1) { return false; }
        jobject item = env->CallObjectMethod(clip, getItem, 0);
        if (item == NULL || !jniOk(env)) { return false; }
        jclass itemCls = env->GetObjectClass(item);
        jmethodID coerce = env->GetMethodID(itemCls, "coerceToText", "(Landroid/content/Context;)Ljava/lang/CharSequence;");
        if (coerce == NULL || !jniOk(env)) { return false; }
        jobject cs = env->CallObjectMethod(item, coerce, app->activity->clazz);
        if (cs == NULL || !jniOk(env)) { return false; }
        jclass csCls = env->FindClass("java/lang/CharSequence");
        jmethodID toStr = env->GetMethodID(csCls, "toString", "()Ljava/lang/String;");
        if (toStr == NULL || !jniOk(env)) { return false; }
        jstring js2 = (jstring)env->CallObjectMethod(cs, toStr);
        if (js2 == NULL || !jniOk(env)) { return false; }
        const char* chars = env->GetStringUTFChars(js2, NULL);
        if (chars == NULL) { return false; }
        out = chars;
        env->ReleaseStringUTFChars(js2, chars);
        return true;
    }

    bool shareText(const std::string& title, const std::string& text) {
        JniScope js;
        JNIEnv* env = js.env;
        if (env == NULL) { return false; }
        jobject activity = app->activity->clazz;
        jclass intentCls = env->FindClass("android/content/Intent");
        if (intentCls == NULL || !jniOk(env)) { return false; }
        jmethodID ctor = env->GetMethodID(intentCls, "<init>", "(Ljava/lang/String;)V");
        jmethodID setType = env->GetMethodID(intentCls, "setType", "(Ljava/lang/String;)Landroid/content/Intent;");
        jmethodID putExtra = env->GetMethodID(intentCls, "putExtra", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;");
        jmethodID createChooser = env->GetStaticMethodID(intentCls, "createChooser", "(Landroid/content/Intent;Ljava/lang/CharSequence;)Landroid/content/Intent;");
        if (ctor == NULL || setType == NULL || putExtra == NULL || createChooser == NULL || !jniOk(env)) { return false; }
        const std::string safeTitle = jniSafe(title, 200);
        const std::string safeText = jniSafe(text, 100000);
        jobject intent = env->NewObject(intentCls, ctor, env->NewStringUTF("android.intent.action.SEND"));
        if (intent == NULL || !jniOk(env)) { return false; }
        env->CallObjectMethod(intent, setType, env->NewStringUTF("text/plain"));
        env->CallObjectMethod(intent, putExtra, env->NewStringUTF("android.intent.extra.SUBJECT"), env->NewStringUTF(safeTitle.c_str()));
        env->CallObjectMethod(intent, putExtra, env->NewStringUTF("android.intent.extra.TEXT"), env->NewStringUTF(safeText.c_str()));
        if (!jniOk(env)) { return false; }
        jobject chooser = env->CallStaticObjectMethod(intentCls, createChooser, intent, env->NewStringUTF(safeTitle.c_str()));
        if (chooser == NULL || !jniOk(env)) { return false; }
        jclass actCls = env->GetObjectClass(activity);
        jmethodID startActivity = env->GetMethodID(actCls, "startActivity", "(Landroid/content/Intent;)V");
        if (startActivity == NULL || !jniOk(env)) { return false; }
        env->CallVoidMethod(activity, startActivity, chooser);
        return jniOk(env);
    }

    std::string getAppFilesDir() {
        JavaVM* java_vm = app->activity->vm;
        JNIEnv* java_env = NULL;

        jint jni_return = java_vm->GetEnv((void**)&java_env, JNI_VERSION_1_6);
        if (jni_return == JNI_ERR)
            throw std::runtime_error("Could not get JNI environment");

        jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
        if (jni_return != JNI_OK)
            throw std::runtime_error("Could not attach to thread");

        jclass native_activity_clazz = java_env->GetObjectClass(app->activity->clazz);
        if (native_activity_clazz == NULL)
            throw std::runtime_error("Could not get MainActivity class");

        jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "getAppDir", "()Ljava/lang/String;");
        if (method_id == NULL)
            throw std::runtime_error("Could not get method ID");

        jstring jstr = (jstring)java_env->CallObjectMethod(app->activity->clazz, method_id);

        const char* _str = java_env->GetStringUTFChars(jstr, NULL);
        std::string str(_str);
        java_env->ReleaseStringUTFChars(jstr, _str);

        jni_return = java_vm->DetachCurrentThread();
        if (jni_return != JNI_OK)
            throw std::runtime_error("Could not detach from thread");

        
        return str;
    }

    const std::vector<DevVIDPID> AIRSPY_VIDPIDS = {
        { 0x1d50, 0x60a1 }
    };

    const std::vector<DevVIDPID> AIRSPYHF_VIDPIDS = {
        { 0x03EB, 0x800C }
    };

    const std::vector<DevVIDPID> HACKRF_VIDPIDS = {
        { 0x1d50, 0x604b },
        { 0x1d50, 0x6089 },
        { 0x1d50, 0xcc15 }
    };

    const std::vector<DevVIDPID> HYDRASDR_VIDPIDS = {
        { 0x1d50, 0x60a1 },
        { 0x38af, 0x0001 }
    };

    const std::vector<DevVIDPID> RTL_SDR_VIDPIDS = {
        { 0x0bda, 0x2832 },
        { 0x0bda, 0x2838 },
        { 0x0413, 0x6680 },
        { 0x0413, 0x6f0f },
        { 0x0458, 0x707f },
        { 0x0ccd, 0x00a9 },
        { 0x0ccd, 0x00b3 },
        { 0x0ccd, 0x00b4 },
        { 0x0ccd, 0x00b5 },
        { 0x0ccd, 0x00b7 },
        { 0x0ccd, 0x00b8 },
        { 0x0ccd, 0x00b9 },
        { 0x0ccd, 0x00c0 },
        { 0x0ccd, 0x00c6 },
        { 0x0ccd, 0x00d3 },
        { 0x0ccd, 0x00d7 },
        { 0x0ccd, 0x00e0 },
        { 0x1554, 0x5020 },
        { 0x15f4, 0x0131 },
        { 0x15f4, 0x0133 },
        { 0x185b, 0x0620 },
        { 0x185b, 0x0650 },
        { 0x185b, 0x0680 },
        { 0x1b80, 0xd393 },
        { 0x1b80, 0xd394 },
        { 0x1b80, 0xd395 },
        { 0x1b80, 0xd397 },
        { 0x1b80, 0xd398 },
        { 0x1b80, 0xd39d },
        { 0x1b80, 0xd3a4 },
        { 0x1b80, 0xd3a8 },
        { 0x1b80, 0xd3af },
        { 0x1b80, 0xd3b0 },
        { 0x1d19, 0x1101 },
        { 0x1d19, 0x1102 },
        { 0x1d19, 0x1103 },
        { 0x1d19, 0x1104 },
        { 0x1f4d, 0xa803 },
        { 0x1f4d, 0xb803 },
        { 0x1f4d, 0xc803 },
        { 0x1f4d, 0xd286 },
        { 0x1f4d, 0xd803 }
    };
}

extern "C" {
    void android_main(struct android_app* app) {
        // Save app instance
        app->onAppCmd = backend::handleAppCmd;
        app->onInputEvent = backend::handleInputEvent;
        backend::app = app;

        // Check if this is the first time we run or not
        if (backend::initialized) {
            flog::warn("android_main called again");
            backend::doPartialInit();
            backend::pauseRendering = false;
            backend::renderLoop();
            return;
        }
        backend::initialized = true;

        // Grab files dir
        std::string appdir = backend::getAppFilesDir();

        // Call main
        char* rootpath = new char[appdir.size() + 1];
        strcpy(rootpath, appdir.c_str());
        char* dummy[] = { "", "-r", rootpath };
        sdrpp_main(3, dummy);
    }
}