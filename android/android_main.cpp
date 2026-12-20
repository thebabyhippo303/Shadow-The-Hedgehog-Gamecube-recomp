// SPDX-License-Identifier: GPL-3.0-only
// Android: the host runs in libmain.so as SDL's main, on SDL's thread, with the arguments the game activity gives
// (GameActivity.getArguments). Its output goes to the log file the activity names first ("--log FILE"); the activity
// shows the end of it when a game stops. The Java side reports the drawing surface coming and going; that is handed
// to the renderer once the host has loaded it.
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

int shadow_host_main(int argc, char** argv);   // host/gc_host.cpp's main, renamed for this library

namespace {
std::atomic<int> g_surface{0};
std::string g_renderer;   // the --eop library the host loads

void surface_to_renderer(int ready) {
    if (g_renderer.empty()) return;
    void* lib = dlopen(g_renderer.c_str(), RTLD_NOW | RTLD_NOLOAD);   // only once the host has loaded it
    if (!lib) return;
    if (auto fn = reinterpret_cast<void (*)(int)>(dlsym(lib, "sagas_gx_android_surface_ready"))) fn(ready);
    dlclose(lib);
}
} // namespace

extern "C" JNIEXPORT void JNICALL Java_org_nimbusrecomp_shadow_GameActivity_nativeSurfaceReady(JNIEnv*, jclass, jboolean ready) {
    g_surface.store(ready ? 1 : 0);
    surface_to_renderer(ready ? 1 : 0);
}

// Called by the host after it loaded the renderer (gc_host.cpp, Android): the surface state so far.
extern "C" void shadow_android_renderer_loaded(const char* path) {
    g_renderer = path ? path : "";
    surface_to_renderer(g_surface.load());
}

extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) {
    std::vector<char*> args(argv, argv + argc);
    if (args.size() >= 3 && !std::strcmp(args[1], "--log")) {   // "--log FILE": the host's output
        if (std::freopen(args[2], "w", stderr)) std::setvbuf(stderr, nullptr, _IOLBF, 0);
        std::freopen(args[2], "a", stdout);
        args.erase(args.begin() + 1, args.begin() + 3);
    }
    for (size_t i = 1; i + 1 < args.size(); ++i)
        if (!std::strcmp(args[i], "--eop")) g_renderer = args[i + 1];
    __android_log_print(ANDROID_LOG_INFO, "shadow", "host starting (%zu arguments)", args.size());
    args.push_back(nullptr);
    const int rc = shadow_host_main(int(args.size() - 1), args.data());
    std::fflush(stderr);
    __android_log_print(ANDROID_LOG_INFO, "shadow", "host stopped (%d)", rc);
    return rc;
}
