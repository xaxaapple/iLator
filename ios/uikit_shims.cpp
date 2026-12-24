// A thin UIKit layer for iOS apps (an .ipa unpacked by IpaInstaller.kt into the macOS bundle layout).
//
// The game's own code is the iOS app's: its UIApplicationDelegate, its UIView / UIViewController / UIWindow users.
// What it calls in UIKit is answered here, mostly by classes that sit on top of the AppKit shims that already run
// Unity and Unreal games (UIView is an NSView, UIWindow an NSWindow, UIApplication an NSApplication), so the window,
// the CAMetalLayer and the run loop are the ones that exist. Anything not implemented is logged by name by the
// runtime, which is the work list for the next build.
//
// Written without a device to run it on: see docs/ios.md for what is known and what is a guess.
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../core/logger.hpp"
#include "../loader/symbol_resolver.hpp"
#include "../objc/objc_runtime.hpp"
#include "../darwin/darwin_abi.hpp"
#include "../game/verified_patch.hpp"
#include "../loader/macho_mapper.hpp"
#include "frameworks_core.hpp"

extern "C" void* darwin_dlopen(const char* path, int mode);  // the runtime's dlopen (darwin_sysctl_env.cpp)

namespace machlator::frameworks {
std::string uikit_remap_path(const std::string& path);
namespace {
constexpr const char* kTag = "UIKit";

struct Rect { double x, y, w, h; };
struct Point { double x, y; };
struct Size { double w, h; };
struct Insets { double top, left, bottom, right; };

template <class R, class... A>
R send(void* self, const char* sel, A... a) {
    return reinterpret_cast<R (*)(void*, objc::SEL, A...)>(objc::mlr_objc_msgSend)(self, objc::register_selector(sel), a...);
}
bool responds(void* obj, const char* sel) {
    return obj && send<bool>(obj, "respondsToSelector:", objc::register_selector(sel));
}
objc::ObjcClass* find_class(const char* n) { return objc::lookup_class(n); }
objc::ObjcClass* ensure_class(const char* name, objc::ObjcClass* super, size_t size) {
    if (objc::ObjcClass* c = objc::lookup_class(name)) return c;
    return objc::register_class(name, super, size);
}
size_t size_of(const objc::ObjcClass* c) { return c ? c->instance_size : sizeof(objc::ObjcObject); }

// A NSString that is made once and kept: the getters below hand the same one back every time.
void* kept_string(const char* s) {
    static std::mutex m;
    static std::unordered_map<std::string, void*> cache;
    std::lock_guard lock(m);
    auto it = cache.find(s);
    if (it != cache.end()) return it->second;
    void* v = cf_make_string(s);
    cache.emplace(s, v);
    return v;
}

std::atomic<bool> g_active{false};  // UIApplicationMain was called
std::atomic<int64_t> g_app_state{1};  // UIApplicationState: 0 active, 1 inactive, 2 background
void* g_app = nullptr;
bool g_idle_timer_disabled = false;
int64_t g_badge = 0;

objc::ObjcClass *g_cls_screen, *g_cls_device, *g_cls_touch, *g_cls_event, *g_cls_screen_mode, *g_cls_view, *g_cls_vc;
objc::ObjcClass* g_cls_nsview = nullptr;
void* g_screen = nullptr;
void* g_device = nullptr;
void* g_event = nullptr;

double screen_scale() {
    const DisplayConfig d = get_display_config();
    return d.scale_factor > 1.0f ? d.scale_factor : 3.0;  // an iPhone's @3x unless the screen says otherwise
}
Rect screen_bounds() {
    const DisplayConfig d = get_display_config();
    const double s = screen_scale();
    return {0, 0, d.width / s, d.height / s};
}
Rect screen_native() {
    const DisplayConfig d = get_display_config();
    return {0, 0, static_cast<double>(d.width), static_cast<double>(d.height)};
}
double now_seconds() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}

// --- UIScreen / UIScreenMode -------------------------------------------------------------------------------------
void* screen_main(objc::ObjcClass*, objc::SEL) {
    if (!g_screen) g_screen = objc::alloc_object(g_cls_screen, sizeof(objc::ObjcObject));
    return g_screen;
}
void* screen_screens(objc::ObjcClass*, objc::SEL) {
    return send<void*>(find_class("NSArray"), "arrayWithObject:", screen_main(nullptr, nullptr));
}
void* screen_mode(objc::ObjcObject*, objc::SEL) {
    static void* mode = objc::alloc_object(g_cls_screen_mode, sizeof(objc::ObjcObject));
    return mode;
}
void* screen_modes(objc::ObjcObject* s, objc::SEL) {
    return send<void*>(find_class("NSArray"), "arrayWithObject:", screen_mode(s, nullptr));
}

// --- UIDevice ------------------------------------------------------------------------------------------------------
void* device_current(objc::ObjcClass*, objc::SEL) {
    if (!g_device) g_device = objc::alloc_object(g_cls_device, sizeof(objc::ObjcObject));
    return g_device;
}

// --- UITouch / UIEvent -------------------------------------------------------------------------------------------
struct TouchObj : objc::ObjcObject {
    double x = 0, y = 0, px = 0, py = 0, ts = 0;
    int64_t phase = 0;  // UITouchPhase: 0 began, 1 moved, 2 stationary, 3 ended, 4 cancelled
    int64_t taps = 1;
    void* view = nullptr;
};
std::unordered_map<int, TouchObj*> g_touches;  // fingers on the screen, by Android pointer id (main thread only)

void* new_mutable_set() {
    return send<void*>(send<void*>(find_class("NSMutableSet"), "alloc"), "init");
}
void* touch_set() {
    void* set = new_mutable_set();
    for (auto& kv : g_touches) send<void>(set, "addObject:", static_cast<void*>(kv.second));
    return set;
}
Point touch_loc(objc::ObjcObject* self, objc::SEL, void*) {
    auto* t = static_cast<TouchObj*>(self);
    return {t->x, t->y};
}
Point touch_prev(objc::ObjcObject* self, objc::SEL, void*) {
    auto* t = static_cast<TouchObj*>(self);
    return {t->px, t->py};
}

// --- UIView / UIViewController / UIWindow bookkeeping --------------------------------------------------------------
std::mutex g_mtx;
std::unordered_map<void*, void*> g_layers;       // view -> its layer
std::unordered_map<void*, void*> g_controller_view;  // controller -> its view
std::unordered_map<void*, void*> g_window_root;  // window -> rootViewController
std::vector<void*> g_views;                      // every UIView made, oldest first (touch targets are looked for here)
std::unordered_map<void*, double> g_view_scale;
std::unordered_map<void*, Rect> g_view_frame;  // UIKit frames are in points; the NSView underneath is in pixels

bool class_chain_implements(const objc::ObjcClass* c, const char* sel) {
    for (; c; c = c->superclass) {
        if (c->from_game && c->methods.find(std::string_view(sel)) != c->methods.end()) return true;
    }
    return false;
}

void* uiview_initWithFrame(objc::ObjcObject* self, objc::SEL op, Rect frame) {
    objc::ObjcSuper sup{self, g_cls_nsview};
    void* r = reinterpret_cast<void* (*)(objc::ObjcSuper*, objc::SEL, Rect)>(objc::mlr_objc_msgSendSuper)(&sup, op, frame);
    if (r) {
        std::lock_guard lock(g_mtx);
        g_views.push_back(r);
        g_view_frame[r] = frame;
    }
    return r;
}
// The window's content view is resized by the NSWindow shim to the display in pixels (2344x1080), and Unity took that for
// points: a 3x render target, an iPad-sized layout and touches that landed in the upper left ninth. UIKit geometry is
// answered from what UIKit code set (or the screen), in points.
Rect uiview_frame(objc::ObjcObject* self, objc::SEL) {
    std::lock_guard lock(g_mtx);
    auto it = g_view_frame.find(self);
    if (it != g_view_frame.end() && it->second.w > 0 && it->second.h > 0) return it->second;
    return screen_bounds();
}
Rect uiview_bounds(objc::ObjcObject* self, objc::SEL) {
    const Rect f = uiview_frame(self, nullptr);
    return {0, 0, f.w, f.h};
}
void uiview_setFrame(objc::ObjcObject* self, objc::SEL op, Rect r) {
    objc::ObjcSuper sup{self, g_cls_nsview};
    reinterpret_cast<void (*)(objc::ObjcSuper*, objc::SEL, Rect)>(objc::mlr_objc_msgSendSuper)(&sup, op, r);
    std::lock_guard lock(g_mtx);
    g_view_frame[self] = r;
}
void uiview_setBounds(objc::ObjcObject* self, objc::SEL, Rect r) {
    std::lock_guard lock(g_mtx);
    Rect& f = g_view_frame[self];
    f.w = r.w;
    f.h = r.h;
}
Rect uiwindow_bounds(objc::ObjcObject*, objc::SEL) { return screen_bounds(); }
void* uiview_layerClass(objc::ObjcClass*, objc::SEL) {
    if (objc::ObjcClass* c = find_class("CALayer")) return c;
    return find_class("CAMetalLayer");
}
void* uiview_layer(objc::ObjcObject* self, objc::SEL) {
    {
        std::lock_guard lock(g_mtx);
        auto it = g_layers.find(self);
        if (it != g_layers.end()) return it->second;
    }
    void* cls = send<void*>(self, "class");
    void* layer_cls = send<void*>(cls, "layerClass");
    if (!layer_cls) layer_cls = find_class("CAMetalLayer");
    void* layer = layer_cls == static_cast<void*>(find_class("CAMetalLayer"))
                      ? send<void*>(layer_cls, "layer")
                      : send<void*>(send<void*>(layer_cls, "alloc"), "init");
    if (layer) objc::retain_object(static_cast<objc::ObjcObject*>(layer));
    std::lock_guard lock(g_mtx);
    g_layers[self] = layer;
    return layer;
}
double uiview_scale(objc::ObjcObject* self, objc::SEL) {
    std::lock_guard lock(g_mtx);
    auto it = g_view_scale.find(self);
    return it != g_view_scale.end() ? it->second : screen_scale();
}
void uiview_setScale(objc::ObjcObject* self, objc::SEL, double s) {
    std::lock_guard lock(g_mtx);
    g_view_scale[self] = s;
}

void* vc_view(objc::ObjcObject* self, objc::SEL) {
    {
        std::lock_guard lock(g_mtx);
        auto it = g_controller_view.find(self);
        if (it != g_controller_view.end() && it->second) return it->second;
    }
    send<void>(self, "loadView");
    void* v = nullptr;
    {
        std::lock_guard lock(g_mtx);
        auto it = g_controller_view.find(self);
        if (it != g_controller_view.end()) v = it->second;
    }
    if (v && responds(self, "viewDidLoad")) send<void>(self, "viewDidLoad");
    return v;
}
void vc_setView(objc::ObjcObject* self, objc::SEL, void* v) {
    if (v) objc::retain_object(static_cast<objc::ObjcObject*>(v));
    std::lock_guard lock(g_mtx);
    g_controller_view[self] = v;
}
void vc_loadView(objc::ObjcObject* self, objc::SEL) {  // the default: a plain full-screen UIView
    void* v = send<void*>(send<void*>(g_cls_view, "alloc"), "initWithFrame:", screen_bounds());
    vc_setView(self, nullptr, v);
}
bool vc_isViewLoaded(objc::ObjcObject* self, objc::SEL) {
    std::lock_guard lock(g_mtx);
    auto it = g_controller_view.find(self);
    return it != g_controller_view.end() && it->second;
}

void* uiwindow_initWithFrame(objc::ObjcObject* self, objc::SEL, Rect frame) {
    // NSWindow's designated initialiser: borderless, buffered, not deferred.
    return send<void*, Rect, uint64_t, uint64_t, bool>(self, "initWithContentRect:styleMask:backing:defer:", frame, 0, 2, false);
}
void uiwindow_setRoot(objc::ObjcObject* self, objc::SEL, void* vc) {
    if (vc) objc::retain_object(static_cast<objc::ObjcObject*>(vc));
    {
        std::lock_guard lock(g_mtx);
        g_window_root[self] = vc;
    }
    if (vc) {
        if (void* v = send<void*>(vc, "view")) send<void>(self, "setContentView:", v);
    }
}
void* uiwindow_root(objc::ObjcObject* self, objc::SEL) {
    std::lock_guard lock(g_mtx);
    auto it = g_window_root.find(self);
    return it != g_window_root.end() ? it->second : nullptr;
}
void uiwindow_makeKeyAndVisible(objc::ObjcObject* self, objc::SEL) {
    void* vc = uiwindow_root(self, nullptr);
    if (vc) {
        if (void* v = send<void*>(vc, "view")) send<void>(self, "setContentView:", v);
        if (responds(vc, "viewWillAppear:")) send<void, bool>(vc, "viewWillAppear:", false);
        if (responds(vc, "viewWillLayoutSubviews")) send<void>(vc, "viewWillLayoutSubviews");
        if (responds(vc, "viewDidLayoutSubviews")) send<void>(vc, "viewDidLayoutSubviews");
    }
    send<void, void*>(self, "makeKeyAndOrderFront:", nullptr);
    if (vc && responds(vc, "viewDidAppear:")) send<void, bool>(vc, "viewDidAppear:", false);
    MLR_LOGI(kTag, "UIWindow %p made key and visible (root controller %p)", static_cast<void*>(self), vc);
}

// --- NSBundle: an iOS app's bundle root is where its Data / assets are, which the importer put in Resources -------------
bool g_ios_bundle = false;
void* g_orig_bundle_path = nullptr;
bool plist_says_ios(const std::string& app_dir) {
    std::ifstream f(app_dir + "/Contents/Info.plist", std::ios::binary);
    if (!f) return false;
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return text.find("iphoneos") != std::string::npos || text.find("UIDeviceFamily") != std::string::npos;
}
void* nsbundle_bundlePath(objc::ObjcObject* self, objc::SEL op) {
    void* orig = g_orig_bundle_path ? reinterpret_cast<void* (*)(objc::ObjcObject*, objc::SEL)>(g_orig_bundle_path)(self, op) : nullptr;
    if (g_ios_bundle && orig && cf_string_utf8(orig) == app_bundle_dir()) {
        static void* res = cf_make_string(app_bundle_dir() + "/Contents/Resources");
        return res;
    }
    return orig;
}
void enable_ios_bundle() {
    if (g_ios_bundle) return;
    g_ios_bundle = true;
    MLR_LOGI(kTag, "iOS bundle: bundlePath is %s/Contents/Resources", app_bundle_dir().c_str());
}

// --- NSBundle of a framework inside the app (UnityFramework.framework): loaded through the runtime's dlopen --------------
// The shims answer -load with NO for a bundle on the disk. Unity's main() does [bundle load] and then asks for
// [bundle principalClass] (Info.plist NSPrincipalClass) to get its UnityFramework instance.
std::mutex g_bundle_mtx;
std::unordered_map<std::string, bool> g_bundle_loaded;

std::string plist_string(objc::ObjcObject* bundle, const char* key) {
    void* v = send<void*>(bundle, "objectForInfoDictionaryKey:", kept_string(key));
    return v ? cf_string_utf8(v) : std::string();
}
bool dbundle_load_impl(objc::ObjcObject* self) {
    const std::string base = cf_string_utf8(send<void*>(self, "bundlePath"));
    {
        std::lock_guard lock(g_bundle_mtx);
        auto it = g_bundle_loaded.find(base);
        if (it != g_bundle_loaded.end()) return it->second;
    }
    std::string exe = plist_string(self, "CFBundleExecutable");
    if (exe.empty()) {
        size_t slash = base.find_last_of('/');
        exe = base.substr(slash == std::string::npos ? 0 : slash + 1);
        const size_t dot = exe.find('.');
        if (dot != std::string::npos) exe.erase(dot);
    }
    bool ok = false;
    const std::string real = uikit_remap_path(base);  // bundlePath says Resources/Frameworks, the files are in MacOS/Frameworks
    for (const std::string& path : {real + "/" + exe, real + "/Contents/MacOS/" + exe}) {
        if (::access(path.c_str(), F_OK) != 0) continue;
        MLR_LOGI(kTag, "-[NSBundle load] %s: dlopen(%s)", base.c_str(), path.c_str());
        ok = darwin_dlopen(path.c_str(), 2) != nullptr;
        break;
    }
    if (!ok) MLR_LOGW(kTag, "-[NSBundle load] %s: no loadable executable '%s'", base.c_str(), exe.c_str());
    std::lock_guard lock(g_bundle_mtx);
    g_bundle_loaded[base] = ok;
    return ok;
}
bool dbundle_load(objc::ObjcObject* self, objc::SEL) { return dbundle_load_impl(self); }
bool dbundle_loadError(objc::ObjcObject* self, objc::SEL, void** err) {
    if (err) *err = nullptr;
    return dbundle_load_impl(self);
}
bool dbundle_isLoaded(objc::ObjcObject* self, objc::SEL) {
    const std::string base = cf_string_utf8(send<void*>(self, "bundlePath"));
    std::lock_guard lock(g_bundle_mtx);
    auto it = g_bundle_loaded.find(base);
    return it != g_bundle_loaded.end() && it->second;
}
void* dbundle_principalClass(objc::ObjcObject* self, objc::SEL) {
    if (!dbundle_isLoaded(self, nullptr)) return nullptr;
    const std::string name = plist_string(self, "NSPrincipalClass");
    if (name.empty()) return nullptr;
    void* c = objc::lookup_class(name.c_str());
    MLR_LOGI(kTag, "-[NSBundle principalClass] '%s' -> %p", name.c_str(), c);
    return c;
}

// --- touches: every Android finger is a UITouch ------------------------------------------------------------------------
// ControlsView sends each pointer (id, phase, position as a fraction of the picture) for an iOS game; the left mouse button
// of a control scheme is still turned into finger 1000 for a scheme that moves the pointer.
struct PendingTouch { int id; int phase; float nx, ny; };  // phase: 0 began, 1 moved, 3 ended, 4 cancelled
std::mutex g_touch_mtx;
std::deque<PendingTouch> g_touch_q;
float g_last_nx = 0.5f, g_last_ny = 0.5f;
bool g_pointer_down = false;
constexpr int kMouseFinger = 1000;

void* find_touch_view() {
    std::lock_guard lock(g_mtx);
    for (auto it = g_views.rbegin(); it != g_views.rend(); ++it) {
        const auto* o = static_cast<const objc::ObjcObject*>(*it);
        if (o && class_chain_implements(o->isa, "touchesBegan:withEvent:")) return *it;
    }
    return nullptr;
}

void deliver_touch(const PendingTouch& p) {
    static int logged = 0;  // the first touches, so a log shows where they go
    void* view = find_touch_view();
    if (!view) {
        if (logged < 30) {
            ++logged;
            MLR_LOGW(kTag, "touch %d phase %d: no game view implements touchesBegan:withEvent:", p.id, p.phase);
        }
        return;
    }
    if (!g_event) g_event = objc::alloc_object(g_cls_event, sizeof(objc::ObjcObject));
    const Rect b = screen_bounds();
    TouchObj* t = nullptr;
    auto it = g_touches.find(p.id);
    if (p.phase == 0) {
        t = static_cast<TouchObj*>(objc::alloc_object(g_cls_touch, sizeof(TouchObj)));
        g_touches[p.id] = t;
        t->x = p.nx * b.w;
        t->y = p.ny * b.h;
        t->px = t->x;
        t->py = t->y;
    } else if (it != g_touches.end()) {
        t = it->second;
        t->px = t->x;
        t->py = t->y;
        t->x = p.nx * b.w;
        t->y = p.ny * b.h;
    } else {
        return;  // a move or an end of a finger that never began
    }
    t->ts = now_seconds();
    t->view = view;
    const char* sel = "touchesMoved:withEvent:";
    switch (p.phase) {
        case 0: t->phase = 0; sel = "touchesBegan:withEvent:"; break;
        case 3: t->phase = 3; sel = "touchesEnded:withEvent:"; break;
        case 4: t->phase = 4; sel = "touchesCancelled:withEvent:"; break;
        default: t->phase = 1; break;
    }
    if (logged < 30 && p.phase != 1) {
        ++logged;
        const auto* o = static_cast<const objc::ObjcObject*>(view);
        MLR_LOGI(kTag, "touch %d phase %d at %.0f,%.0f of %.0fx%.0f points -> %s %p (%s: %d)", p.id, p.phase, t->x, t->y, b.w, b.h,
                 o->isa && o->isa->name ? o->isa->name : "?", view, sel, responds(view, sel) ? 1 : 0);
    }
    void* changed = new_mutable_set();
    send<void>(changed, "addObject:", static_cast<void*>(t));
    if (responds(view, sel)) send<void, void*, void*>(view, sel, changed, g_event);
    if (p.phase == 3 || p.phase == 4) g_touches.erase(p.id);
}

// --- UIApplicationMain --------------------------------------------------------------------------------------------------
void post_notification(const char* name) {
    void* center = send<void*>(find_class("NSNotificationCenter"), "defaultCenter");
    if (center) send<void, void*, void*>(center, "postNotificationName:object:", kept_string(name), g_app);
}

int ui_application_main(int argc, char** argv, void* principal_name, void* delegate_name) {
    (void)argv;
    g_active.store(true);
    if (plist_says_ios(app_bundle_dir())) enable_ios_bundle();
    const std::string principal = principal_name ? cf_string_utf8(principal_name) : std::string();
    const std::string delegate = delegate_name ? cf_string_utf8(delegate_name) : std::string();
    MLR_LOGI(kTag, "UIApplicationMain(argc=%d, principal '%s', delegate '%s')", argc, principal.c_str(), delegate.c_str());

    objc::ObjcClass* app_cls = principal.empty() ? find_class("UIApplication") : find_class(principal.c_str());
    if (!app_cls) app_cls = find_class("UIApplication");
    g_app = send<void*>(app_cls, "sharedApplication");

    objc::ObjcClass* dcls = delegate.empty() ? nullptr : find_class(delegate.c_str());
    if (!dcls) {
        auto all = objc::game_classes_implementing("application:didFinishLaunchingWithOptions:");
        if (all.size() == 1) dcls = all[0];
        else MLR_LOGW(kTag, "no application delegate: '%s' is not a class and %zu classes implement "
                      "application:didFinishLaunchingWithOptions:", delegate.c_str(), all.size());
    }
    void* del = nullptr;
    if (dcls) {
        del = send<void*>(send<void*>(dcls, "alloc"), "init");
        send<void, void*>(g_app, "setDelegate:", del);
        MLR_LOGI(kTag, "delegate %s %p", dcls->name ? dcls->name : "?", del);
    }
    if (del) {
        if (responds(del, "application:willFinishLaunchingWithOptions:")) {
            send<bool, void*, void*>(del, "application:willFinishLaunchingWithOptions:", g_app, nullptr);
        }
        MLR_LOGI(kTag, "[delegate application:didFinishLaunchingWithOptions:]");
        const bool ok = send<bool, void*, void*>(del, "application:didFinishLaunchingWithOptions:", g_app, nullptr);
        MLR_LOGI(kTag, "didFinishLaunchingWithOptions returned %d", ok ? 1 : 0);
    }
    post_notification("UIApplicationDidFinishLaunchingNotification");
    g_app_state.store(0);
    if (del && responds(del, "applicationDidBecomeActive:")) send<void, void*>(del, "applicationDidBecomeActive:", g_app);
    post_notification("UIApplicationDidBecomeActiveNotification");
    send<void>(g_app, "run");
    return 0;
}
// getsectiondata(mh, segname, sectname, &size): the section's address in memory (its addr moved by the image's slide).
// UnityFramework calls it without checking for NULL; it is a weak import, so an unimplemented one is a call through 0.
uint8_t* ui_getsectiondata(const uint8_t* mh, const char* seg, const char* sect, unsigned long* size) {
    if (size) *size = 0;
    if (!mh || !seg || !sect) return nullptr;
    uint32_t magic = 0, ncmds = 0;
    std::memcpy(&magic, mh, 4);
    std::memcpy(&ncmds, mh + 16, 4);
    if (magic != 0xfeedfacfu) return nullptr;
    intptr_t slide = 0;
    bool have_slide = false;
    const uint8_t* p = mh + 32;
    for (uint32_t i = 0; i < ncmds && !have_slide; ++i) {
        uint32_t cmd = 0, csize = 0;
        std::memcpy(&cmd, p, 4);
        std::memcpy(&csize, p + 4, 4);
        if (cmd == 0x19) {  // LC_SEGMENT_64 that maps the start of the file (__TEXT)
            uint64_t vmaddr = 0, fileoff = 0, filesize = 0;
            std::memcpy(&vmaddr, p + 24, 8);
            std::memcpy(&fileoff, p + 40, 8);
            std::memcpy(&filesize, p + 48, 8);
            if (fileoff == 0 && filesize != 0) {
                slide = reinterpret_cast<intptr_t>(mh) - static_cast<intptr_t>(vmaddr);
                have_slide = true;
            }
        }
        if (csize == 0) break;
        p += csize;
    }
    if (!have_slide) return nullptr;
    p = mh + 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd = 0, csize = 0;
        std::memcpy(&cmd, p, 4);
        std::memcpy(&csize, p + 4, 4);
        if (cmd == 0x19 && std::strncmp(reinterpret_cast<const char*>(p + 8), seg, 16) == 0) {
            uint32_t nsects = 0;
            std::memcpy(&nsects, p + 64, 4);
            const uint8_t* sp = p + 72;  // section_64 entries, 80 bytes each
            for (uint32_t k = 0; k < nsects; ++k, sp += 80) {
                if (std::strncmp(reinterpret_cast<const char*>(sp), sect, 16) != 0) continue;
                uint64_t addr = 0, sz = 0;
                std::memcpy(&addr, sp + 32, 8);
                std::memcpy(&sz, sp + 40, 8);
                if (size) *size = static_cast<unsigned long>(sz);
                return reinterpret_cast<uint8_t*>(static_cast<intptr_t>(addr) + slide);
            }
            return nullptr;
        }
        if (csize == 0) break;
        p += csize;
    }
    return nullptr;
}
// --- NSMapTable (Foundation, missing in the shims; UnityFramework's DisplayManager keeps its per-screen data in one) ---------
struct MapObj : objc::ObjcObject { void* impl; };
struct MapImpl {
    std::mutex m;
    std::unordered_map<void*, void*> kv;  // keys by identity (pointer), as NSMapTable with pointer options
};
objc::ObjcClass* g_cls_maptable = nullptr;
MapImpl* map_impl(objc::ObjcObject* o) {
    auto* m = static_cast<MapObj*>(o);
    if (!m->impl) m->impl = new MapImpl();
    return static_cast<MapImpl*>(m->impl);
}
void* map_new(objc::ObjcClass*, objc::SEL) {
    auto* o = static_cast<MapObj*>(objc::alloc_object(g_cls_maptable, sizeof(MapObj)));
    o->impl = nullptr;
    return o;
}
void* map_new2(objc::ObjcClass* c, objc::SEL s, uint64_t, uint64_t) { return map_new(c, s); }
void* map_self(objc::ObjcObject* self, objc::SEL) { return self; }
void* map_self3(objc::ObjcObject* self, objc::SEL, uint64_t, uint64_t, uint64_t) { return self; }
void map_set(objc::ObjcObject* self, objc::SEL, void* obj, void* key) {
    MapImpl* m = map_impl(self);
    if (obj) objc::retain_object(static_cast<objc::ObjcObject*>(obj));
    std::lock_guard lock(m->m);
    m->kv[key] = obj;
}
void* map_get(objc::ObjcObject* self, objc::SEL, void* key) {
    MapImpl* m = map_impl(self);
    std::lock_guard lock(m->m);
    auto it = m->kv.find(key);
    return it == m->kv.end() ? nullptr : it->second;
}
void map_remove(objc::ObjcObject* self, objc::SEL, void* key) {
    MapImpl* m = map_impl(self);
    std::lock_guard lock(m->m);
    m->kv.erase(key);
}
void map_clear(objc::ObjcObject* self, objc::SEL) {
    MapImpl* m = map_impl(self);
    std::lock_guard lock(m->m);
    m->kv.clear();
}
uint64_t map_count(objc::ObjcObject* self, objc::SEL) {
    MapImpl* m = map_impl(self);
    std::lock_guard lock(m->m);
    return m->kv.size();
}

// An object that answers -init... with itself: the stand-in for UIKit classes that only have to exist (text views, gesture
// recognizers, toolbars). The runtime answers an unimplemented -init with nil, and the code after it then reads a field of nil.
void* ui_self(objc::ObjcObject* self, objc::SEL) { return self; }
void* ui_self1(objc::ObjcObject* self, objc::SEL, void*) { return self; }
void* ui_self2(objc::ObjcObject* self, objc::SEL, void*, void*) { return self; }
void* ui_self3(objc::ObjcObject* self, objc::SEL, int64_t, void*, void*) { return self; }
void* ui_self_rect(objc::ObjcObject* self, objc::SEL, Rect) { return self; }
void* placeholder_of(objc::ObjcClass* c) {
    static std::mutex m;
    static std::unordered_map<objc::ObjcClass*, void*> made;
    std::lock_guard lock(m);
    auto it = made.find(c);
    if (it != made.end()) return it->second;
    void* o = objc::alloc_object(c, sizeof(objc::ObjcObject));
    made.emplace(c, o);
    return o;
}
Rect coord_identity(objc::ObjcObject*, objc::SEL, Rect r, void*) { return r; }
Point coord_identity_pt(objc::ObjcObject*, objc::SEL, Point p, void*) { return p; }
void* screen_coord_space(objc::ObjcObject* self, objc::SEL) { return self; }
// --- CADisplayLink: what drives a Unity iOS game's frames (UnityDisplayLink). Fired by an NSTimer on the main thread. -----------
struct LinkObj : objc::ObjcObject {
    void* target;
    objc::SEL sel;
    void* timer;
    int64_t fps;     // preferredFramesPerSecond; 0 = the default
    double ts, dur;
    bool paused, valid;
};
struct FrameRateRange { float minimum, maximum, preferred; };
objc::ObjcClass* g_cls_link = nullptr;
double link_interval(const LinkObj* l) {
    double fps = l->fps > 0 ? static_cast<double>(l->fps) : 60.0;
    return 1.0 / fps;
}
void* link_make(objc::ObjcClass*, objc::SEL, void* target, objc::SEL sel) {
    auto* l = static_cast<LinkObj*>(objc::alloc_object(g_cls_link, sizeof(LinkObj)));
    if (target) objc::retain_object(static_cast<objc::ObjcObject*>(target));
    l->target = target;
    l->sel = sel;
    l->timer = nullptr;
    l->fps = 0;
    l->ts = 0;
    l->dur = 1.0 / 60.0;
    l->paused = false;
    l->valid = true;
    return l;
}
void link_fire(objc::ObjcObject* self, objc::SEL, void*) {
    auto* l = static_cast<LinkObj*>(self);
    if (!l->valid || l->paused || !l->target) return;
    l->ts = now_seconds();
    l->dur = link_interval(l);
    send<void, void*>(l->target, l->sel, static_cast<void*>(l));
}
void link_stop(LinkObj* l) {
    if (void* t = l->timer) {
        l->timer = nullptr;
        send<void>(t, "invalidate");
    }
}
void link_start(LinkObj* l) {
    link_stop(l);
    if (!l->valid) return;
    l->timer = send<void*, double, void*, objc::SEL, void*, bool>(
        find_class("NSTimer"), "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", link_interval(l),
        static_cast<void*>(l), objc::register_selector("mlrDisplayLinkFire:"), nullptr, true);
}
void link_add(objc::ObjcObject* self, objc::SEL, void*, void*) { link_start(static_cast<LinkObj*>(self)); }
void link_remove(objc::ObjcObject* self, objc::SEL, void*, void*) { link_stop(static_cast<LinkObj*>(self)); }
void link_invalidate(objc::ObjcObject* self, objc::SEL) {
    auto* l = static_cast<LinkObj*>(self);
    l->valid = false;
    link_stop(l);
}
void link_setFps(objc::ObjcObject* self, objc::SEL, int64_t fps) {
    auto* l = static_cast<LinkObj*>(self);
    l->fps = fps;
    if (l->timer) link_start(l);
}
void link_setRange(objc::ObjcObject* self, objc::SEL, FrameRateRange r) {
    const float want = r.preferred > 0 ? r.preferred : r.maximum;
    link_setFps(self, nullptr, want > 0 ? static_cast<int64_t>(want + 0.5f) : 0);
}

// --- weak libSystem imports that an iOS build of Unity calls without testing them for NULL ---------------------------------
// (_NXGetLocalArchInfo: the CPU's name for SystemInfo, with "<unknown>" as the fallback; _vm_map). A weak import that the
// runtime does not provide is a null pointer, and calling it is PC = 0 (x16 = 0 in the 2026-12-21 07:53 crash).
struct NXArchInfo {
    const char* name;
    int32_t cputype;
    int32_t cpusubtype;
    int32_t byteorder;  // NX_LittleEndian = 1
    const char* description;
};
void* ui_NSStringFromClass(const objc::ObjcClass* c) {
    return c && c->name ? cf_make_string(c->name) : nullptr;
}
const NXArchInfo* ui_NXGetLocalArchInfo() {
    static const NXArchInfo info = {"arm64", 0x0100000c, 0, 1, "arm64"};
    return &info;
}
// vm_map(task, &address, size, mask, flags, object, offset, copy, cur_prot, max_prot, inheritance): the anonymous case only.
int ui_vm_map(uint32_t, uint64_t* address, uint64_t size, uint64_t mask, int flags, uint32_t object, uint64_t, int,
              int cur_prot, int, int) {
    (void)mask;
    if (!address || size == 0) return 4;  // KERN_INVALID_ARGUMENT
    if (object != 0) return 46;           // KERN_NOT_SUPPORTED: a memory object (a mapped file or a port)
    const bool anywhere = (flags & 1) != 0;  // VM_FLAGS_ANYWHERE
    int prot = 0;
    if (cur_prot & 1) prot |= PROT_READ;
    if (cur_prot & 2) prot |= PROT_WRITE;
    if (cur_prot & 4) prot |= PROT_EXEC;
    void* want = anywhere ? nullptr : reinterpret_cast<void*>(*address);
    void* r = ::mmap(want, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | (anywhere ? 0 : MAP_FIXED), -1, 0);
    if (r == MAP_FAILED) return 3;  // KERN_NO_SPACE
    *address = reinterpret_cast<uint64_t>(r);
    return 0;
}

// --- a minimal Swift runtime: object allocation and reference counting, nothing that needs type metadata -----------------
// The code of an iOS build that is written in Swift (a few helpers in UnityFramework, the ad SDKs of HeadOn) calls these; without
// them swift_allocObject is a stub that returns 0, and the first store into the "object" faults (UnityFramework+0x4e098: 
// a 24-byte box, swift_allocObject(metadata, 0x18, 7), then str xzr, [x21, #16]).
// Objects are never freed (retain / release do nothing): small and leaking, but it runs. Anything that needs real metadata
// (swift_getGenericMetadata, swift_getTypeByMangledName..., swift_dynamicCast, witness tables, async tasks) is still missing.
void* sw_allocObject(void* metadata, size_t size, size_t align_mask) {
    size_t align = align_mask + 1;
    if (align < 16) align = 16;
    if (size < 16) size = 16;
    size = (size + align - 1) & ~(align - 1);
    void* p = ::aligned_alloc(align, size);
    if (!p) return nullptr;
    std::memset(p, 0, size);
    auto* w = static_cast<uintptr_t*>(p);
    w[0] = reinterpret_cast<uintptr_t>(metadata);
    w[1] = 3;  // inline refcount of a new object: unowned 1, pure Swift dealloc
    return p;
}
void* sw_initObject(void* metadata, void* object) {  // swift_initStackObject / swift_initStaticObject
    auto* w = static_cast<uintptr_t*>(object);
    w[0] = reinterpret_cast<uintptr_t>(metadata);
    w[1] = 3;
    return object;
}
void* sw_identity(void* o) { return o; }
void* sw_identity_n(void* o, uint32_t) { return o; }
void sw_nop1(void*) {}
void sw_nop_n(void*, uint32_t) {}
void sw_nop3(void*, size_t, size_t) {}
bool sw_unique(void*) { return true; }
void* sw_slowAlloc(size_t size, size_t align_mask) {
    const size_t align = align_mask + 1;
    return align <= 16 ? ::malloc(size ? size : 1) : ::aligned_alloc(align, (size + align - 1) & ~(align - 1));
}
void sw_slowDealloc(void* p, size_t, size_t) { ::free(p); }
void sw_beginAccess(void*, void*, uintptr_t, void*) {}
void sw_endAccess(void*) {}
void sw_once(uintptr_t* predicate, void (*fn)(void*), void* context) {
    static std::mutex m;
    if (__atomic_load_n(predicate, __ATOMIC_ACQUIRE) == ~uintptr_t(0)) return;
    std::lock_guard lock(m);
    if (*predicate == ~uintptr_t(0)) return;
    fn(context);
    __atomic_store_n(predicate, ~uintptr_t(0), __ATOMIC_RELEASE);
}

// Swift classes that are ObjC classes are their own metadata: these three answer with the argument.
// swift_getTypeByMangledName...: there is no real metadata, so one stand-in type of size 0 whose value operations do nothing and
// whose optional is always nil. Code that reads metadata[-1] (the value witness table) then runs on instead of faulting at -8
// (HeadOn, +[IASDKCore initialize], 2026-12-22).
void* vw_copy(void* dest, void*, void*) { return dest; }
void vw_destroy(void*, void*) {}
unsigned vw_getEnumTag(const void*, unsigned, const void*) { return 1; }  // "the first empty case": nil
void vw_storeEnumTag(void*, unsigned, unsigned, const void*) {}
struct ValueWitnessTable {
    void* initializeBufferWithCopyOfBuffer;
    void* destroy;
    void* initializeWithCopy;
    void* assignWithCopy;
    void* initializeWithTake;
    void* assignWithTake;
    void* getEnumTagSinglePayload;
    void* storeEnumTagSinglePayload;
    size_t size;
    size_t stride;
    uint32_t flags;
    uint32_t extra_inhabitants;
};
struct StandInType {
    const ValueWitnessTable* witnesses;  // metadata[-1]
    uintptr_t kind;                      // the metadata starts here; 0x200 = struct
    uintptr_t padding[30];
};
void* sw_typeByMangledName() {
    static const ValueWitnessTable table = {
        reinterpret_cast<void*>(&vw_copy), reinterpret_cast<void*>(&vw_destroy), reinterpret_cast<void*>(&vw_copy),
        reinterpret_cast<void*>(&vw_copy), reinterpret_cast<void*>(&vw_copy), reinterpret_cast<void*>(&vw_copy),
        reinterpret_cast<void*>(&vw_getEnumTag), reinterpret_cast<void*>(&vw_storeEnumTag), 0, 1, 7, 0};
    static StandInType type = {&table, 0x200, {}};
    return &type.kind;
}

// GameKitWrapper.framework (Unity's Apple GameKit package) is Swift; without a Swift runtime its first object is nil and the
// first field read faults (the 2026-12-20 23:01 crash, GameKitWrapper+0x18764 on an IL2CPP thread). Game Center is not here
// anyway: every function the game binds from it is a stub that does nothing and returns 0 (false / nil / 0 players).
long gamekit_stub() { return 0; }
void* gamekit_lookup(const char* symbol) {
    (void)symbol;
    return reinterpret_cast<void*>(&gamekit_stub);
}
bool ui_false_fn() { return false; }
void ui_noop_fn() {}
}  // namespace

// ---- called from frameworks_core.cpp ---------------------------------------------------------------------------------------
bool uikit_active() { return g_active.load(std::memory_order_relaxed); }
bool uikit_ios_bundle() { return g_ios_bundle; }

// An iOS app looks for its frameworks under bundlePath/Frameworks, and bundlePath is Contents/Resources here (that is
// where Data/ is). IpaInstaller keeps Frameworks next to the executable, where the binary's rpath points.
std::string uikit_remap_path(const std::string& path) {
    if (!g_ios_bundle) return path;
    static const std::string from = app_bundle_dir() + "/Contents/Resources/Frameworks";
    static const std::string to = app_bundle_dir() + "/Contents/MacOS/Frameworks";
    if (path.size() >= from.size() && path.compare(0, from.size(), from) == 0 &&
        (path.size() == from.size() || path[from.size()] == '/')) {
        return to + path.substr(from.size());
    }
    return path;
}

void uikit_touch(int id, int phase, float nx, float ny) {
    if (!uikit_active() || !std::isfinite(nx) || !std::isfinite(ny)) return;
    std::lock_guard lock(g_touch_mtx);
    if (g_touch_q.size() > 4096) return;
    g_touch_q.push_back({id, phase, nx, ny});
}
void uikit_note_pointer(float nx, float ny) {
    if (!uikit_active() || !std::isfinite(nx) || !std::isfinite(ny)) return;
    std::lock_guard lock(g_touch_mtx);
    g_last_nx = nx;
    g_last_ny = ny;
    if (g_pointer_down) g_touch_q.push_back({kMouseFinger, 1, nx, ny});
}
void uikit_note_button(int button, bool down) {
    if (!uikit_active() || button != kMouseLeft) return;
    std::lock_guard lock(g_touch_mtx);
    if (down == g_pointer_down) return;
    g_pointer_down = down;
    g_touch_q.push_back({kMouseFinger, down ? 0 : 3, g_last_nx, g_last_ny});
}
void uikit_pump() {
    if (!uikit_active()) return;
    for (int n = 0; n < 256; ++n) {
        PendingTouch p;
        {
            std::lock_guard lock(g_touch_mtx);
            if (g_touch_q.empty()) return;
            p = g_touch_q.front();
            g_touch_q.pop_front();
        }
        deliver_touch(p);
    }
}
void uikit_app_focus(bool active) {
    if (!uikit_active() || !g_app) return;
    void* del = send<void*>(g_app, "delegate");
    g_app_state.store(active ? 0 : 2);
    if (active) {
        if (del && responds(del, "applicationWillEnterForeground:")) send<void, void*>(del, "applicationWillEnterForeground:", g_app);
        post_notification("UIApplicationWillEnterForegroundNotification");
        if (del && responds(del, "applicationDidBecomeActive:")) send<void, void*>(del, "applicationDidBecomeActive:", g_app);
        post_notification("UIApplicationDidBecomeActiveNotification");
    } else {
        if (del && responds(del, "applicationWillResignActive:")) send<void, void*>(del, "applicationWillResignActive:", g_app);
        post_notification("UIApplicationWillResignActiveNotification");
        if (del && responds(del, "applicationDidEnterBackground:")) send<void, void*>(del, "applicationDidEnterBackground:", g_app);
        post_notification("UIApplicationDidEnterBackgroundNotification");
    }
}

// UnityFramework of POOLS (Unity 6000.3.24, UUID 0c9266cc-60e8-35f1-890f-2f5c69be2777): the Swift function at +0x45b00 is called by
// IL2CPP code on a worker thread; its Swift code builds String(describing:), Dictionary and Hasher values from generic metadata
// (swift_getTypeByMangledNameInContext, swift_getMetatypeMetadata ...), which no minimal Swift runtime provides: it faulted
// at +0x1e75c. The function returns 0 at once ("mov x0, #0; ret"); the words are compared first, so another build is left alone.
void uikit_patch_image(loader::LoadedImage& img) {
    static const char kSuffix[] = "/UnityFramework.framework/UnityFramework";
    const std::string& p = img.parsed.path;
    const size_t n = sizeof(kSuffix) - 1;
    if (p.size() < n || p.compare(p.size() - n, n, kSuffix) != 0) return;
    static const game::VerifiedInsnPatch words[] = {
        {"UnityFramework Swift entry +0x45b00 returns 0 (1/2)", 0x45b00, 0xa9be4ff4, 0xd2800000},
        {"UnityFramework Swift entry +0x45b00 returns 0 (2/2)", 0x45b04, 0xa9017bfd, 0xd65f03c0},
        // The two generic "start a Swift Task" helpers behind the other exported async functions (entries at +0x45be0, +0x46458,
        // +0x46cd0, +0x47208 and +0x45c04, +0x4647c, +0x46cf4, +0x47318). They return nothing, so "ret" at once is enough;
        // the completion callbacks of those calls never fire. Faulted at +0x47240 (2026-12-22 08:54).
        {"UnityFramework Swift task launcher +0x4720c does nothing", 0x4720c, 0xa9bc5ff8, 0xd65f03c0},
        {"UnityFramework Swift task launcher +0x4731c does nothing", 0x4731c, 0xa9ba6ffc, 0xd65f03c0},
    };
    game::apply_patch_group(img.base, words, 4, "unity swift entries");
}

void register_uikit_shims(loader::SymbolResolver& resolver) {
    using objc::register_class_method;
    using objc::register_method;
    using IMP = objc::IMP;
    auto imp = [](auto f) { return reinterpret_cast<IMP>(f); };

    objc::ObjcClass* nsobj = find_class("NSObject");
    objc::ObjcClass* nsresponder = find_class("NSResponder");
    objc::ObjcClass* nsapp = find_class("NSApplication");
    objc::ObjcClass* nswindow = find_class("NSWindow");
    g_cls_nsview = find_class("NSView");
    objc::ObjcClass* nsvc = find_class("NSViewController");
    if (!nsobj) {
        MLR_LOGW(kTag, "NSObject is not registered yet: UIKit shims not registered");
        return;
    }
    objc::ObjcClass* responder_base = nsresponder ? nsresponder : nsobj;
    objc::ObjcClass* ui_responder = ensure_class("UIResponder", responder_base, size_of(responder_base));
    objc::ObjcClass* ui_app = ensure_class("UIApplication", nsapp ? nsapp : ui_responder, size_of(nsapp ? nsapp : ui_responder));
    objc::ObjcClass* ui_window = ensure_class("UIWindow", nswindow ? nswindow : ui_responder, size_of(nswindow ? nswindow : ui_responder));
    g_cls_view = ensure_class("UIView", g_cls_nsview ? g_cls_nsview : ui_responder, size_of(g_cls_nsview ? g_cls_nsview : ui_responder));
    g_cls_vc = ensure_class("UIViewController", nsvc ? nsvc : ui_responder, size_of(nsvc ? nsvc : ui_responder));
    g_cls_screen = ensure_class("UIScreen", nsobj, sizeof(objc::ObjcObject));
    g_cls_screen_mode = ensure_class("UIScreenMode", nsobj, sizeof(objc::ObjcObject));
    g_cls_device = ensure_class("UIDevice", nsobj, sizeof(objc::ObjcObject));
    g_cls_touch = ensure_class("UITouch", nsobj, sizeof(TouchObj));
    g_cls_event = ensure_class("UIEvent", nsobj, sizeof(objc::ObjcObject));

    // UIApplication
    register_method(ui_app, "applicationState", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return g_app_state.load(); }));
    register_method(ui_app, "isIdleTimerDisabled", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return g_idle_timer_disabled; }));
    register_method(ui_app, "setIdleTimerDisabled:", imp(+[](objc::ObjcObject*, objc::SEL, bool v) { g_idle_timer_disabled = v; }));
    register_method(ui_app, "statusBarOrientation", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 3; }));
    register_method(ui_app, "isStatusBarHidden", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(ui_app, "setStatusBarHidden:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(ui_app, "setStatusBarHidden:withAnimation:", imp(+[](objc::ObjcObject*, objc::SEL, bool, int64_t) {}));
    register_method(ui_app, "setStatusBarStyle:", imp(+[](objc::ObjcObject*, objc::SEL, int64_t) {}));
    register_method(ui_app, "canOpenURL:", imp(+[](objc::ObjcObject*, objc::SEL, void*) -> bool { return false; }));
    register_method(ui_app, "openURL:", imp(+[](objc::ObjcObject*, objc::SEL, void*) -> bool { return false; }));
    register_method(ui_app, "openURL:options:completionHandler:", imp(+[](objc::ObjcObject*, objc::SEL, void*, void*, void*) {}));
    register_method(ui_app, "beginReceivingRemoteControlEvents", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(ui_app, "endReceivingRemoteControlEvents", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(ui_app, "registerForRemoteNotifications", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(ui_app, "isRegisteredForRemoteNotifications", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
    register_method(ui_app, "isProtectedDataAvailable", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(ui_app, "applicationIconBadgeNumber", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return g_badge; }));
    register_method(ui_app, "setApplicationIconBadgeNumber:", imp(+[](objc::ObjcObject*, objc::SEL, int64_t n) { g_badge = n; }));
    register_method(ui_app, "beginBackgroundTaskWithExpirationHandler:", imp(+[](objc::ObjcObject*, objc::SEL, void*) -> uint64_t { return 1; }));
    register_method(ui_app, "beginBackgroundTaskWithName:expirationHandler:", imp(+[](objc::ObjcObject*, objc::SEL, void*, void*) -> uint64_t { return 1; }));
    register_method(ui_app, "endBackgroundTask:", imp(+[](objc::ObjcObject*, objc::SEL, uint64_t) {}));
    register_method(ui_app, "backgroundTimeRemaining", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 1.7976931348623157e308; }));
    register_method(ui_app, "supportedInterfaceOrientationsForWindow:", imp(+[](objc::ObjcObject*, objc::SEL, void*) -> uint64_t { return 24; }));
    register_method(ui_app, "connectedScenes", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return send<void*>(find_class("NSSet"), "set"); }));
    register_method(ui_app, "openSessions", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return send<void*>(find_class("NSSet"), "set"); }));
    register_method(ui_app, "preferredContentSizeCategory", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return kept_string("UICTContentSizeCategoryL"); }));

    // UIScreen
    register_class_method(g_cls_screen, "mainScreen", imp(&screen_main));
    register_class_method(g_cls_screen, "screens", imp(&screen_screens));
    register_method(g_cls_screen, "bounds", imp(+[](objc::ObjcObject*, objc::SEL) -> Rect { return screen_bounds(); }));
    register_method(g_cls_screen, "applicationFrame", imp(+[](objc::ObjcObject*, objc::SEL) -> Rect { return screen_bounds(); }));
    register_method(g_cls_screen, "nativeBounds", imp(+[](objc::ObjcObject*, objc::SEL) -> Rect { return screen_native(); }));
    register_method(g_cls_screen, "scale", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return screen_scale(); }));
    register_method(g_cls_screen, "nativeScale", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return screen_scale(); }));
    register_method(g_cls_screen, "maximumFramesPerSecond", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t {
        const float hz = get_display_config().refresh_hz;
        return static_cast<int64_t>(hz > 1.0f ? hz + 0.5f : 60.0f);
    }));
    register_method(g_cls_screen, "brightness", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 0.5; }));
    register_method(g_cls_screen, "setBrightness:", imp(+[](objc::ObjcObject*, objc::SEL, double) {}));
    register_method(g_cls_screen, "currentMode", imp(&screen_mode));
    register_method(g_cls_screen, "preferredMode", imp(&screen_mode));
    register_method(g_cls_screen, "availableModes", imp(&screen_modes));
    register_method(g_cls_screen_mode, "size", imp(+[](objc::ObjcObject*, objc::SEL) -> Size {
        const Rect r = screen_native();
        return {r.w, r.h};
    }));
    register_method(g_cls_screen_mode, "pixelAspectRatio", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 1.0; }));

    // UIDevice
    register_class_method(g_cls_device, "currentDevice", imp(&device_current));
    // A stable-for-this-run vendor identifier. Unity reads [[[UIDevice currentDevice] identifierForVendor] UUIDString] and
    // strlen()s it: a nil there was the crash of the 2026-12-20 18:47 log.
    register_method(g_cls_device, "identifierForVendor", imp(+[](objc::ObjcObject*, objc::SEL) -> void* {
        static void* uuid = [] {
            void* u = send<void*>(find_class("NSUUID"), "UUID");
            if (u) objc::retain_object(static_cast<objc::ObjcObject*>(u));
            return u;
        }();
        return uuid;
    }));
    register_method(g_cls_device, "systemVersion", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return kept_string("18.5"); }));
    register_method(g_cls_device, "systemName", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return kept_string("iOS"); }));
    register_method(g_cls_device, "model", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return kept_string("iPhone"); }));
    register_method(g_cls_device, "localizedModel", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return kept_string("iPhone"); }));
    register_method(g_cls_device, "name", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return kept_string("iPhone"); }));
    register_method(g_cls_device, "userInterfaceIdiom", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 0; }));
    register_method(g_cls_device, "orientation", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 3; }));
    register_method(g_cls_device, "isGeneratingDeviceOrientationNotifications", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_device, "beginGeneratingDeviceOrientationNotifications", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(g_cls_device, "endGeneratingDeviceOrientationNotifications", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(g_cls_device, "isMultitaskingSupported", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_device, "isBatteryMonitoringEnabled", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
    register_method(g_cls_device, "setBatteryMonitoringEnabled:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_device, "batteryLevel", imp(+[](objc::ObjcObject*, objc::SEL) -> float { return -1.0f; }));
    register_method(g_cls_device, "batteryState", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 0; }));

    // UITouch / UIEvent
    register_method(g_cls_touch, "locationInView:", imp(&touch_loc));
    register_method(g_cls_touch, "preciseLocationInView:", imp(&touch_loc));
    register_method(g_cls_touch, "previousLocationInView:", imp(&touch_prev));
    register_method(g_cls_touch, "precisePreviousLocationInView:", imp(&touch_prev));
    register_method(g_cls_touch, "phase", imp(+[](objc::ObjcObject* s, objc::SEL) -> int64_t { return static_cast<TouchObj*>(s)->phase; }));
    register_method(g_cls_touch, "tapCount", imp(+[](objc::ObjcObject* s, objc::SEL) -> int64_t { return static_cast<TouchObj*>(s)->taps; }));
    register_method(g_cls_touch, "timestamp", imp(+[](objc::ObjcObject* s, objc::SEL) -> double { return static_cast<TouchObj*>(s)->ts; }));
    register_method(g_cls_touch, "view", imp(+[](objc::ObjcObject* s, objc::SEL) -> void* { return static_cast<TouchObj*>(s)->view; }));
    register_method(g_cls_touch, "type", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 0; }));
    register_method(g_cls_touch, "majorRadius", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 10.0; }));
    register_method(g_cls_touch, "majorRadiusTolerance", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 1.0; }));
    register_method(g_cls_touch, "force", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 0.0; }));
    register_method(g_cls_touch, "maximumPossibleForce", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 1.0; }));
    register_method(g_cls_event, "allTouches", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return touch_set(); }));
    register_method(g_cls_event, "touchesForView:", imp(+[](objc::ObjcObject*, objc::SEL, void*) -> void* { return touch_set(); }));
    register_method(g_cls_event, "type", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 0; }));
    register_method(g_cls_event, "timestamp", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return now_seconds(); }));

    // UIView
    register_class_method(g_cls_view, "layerClass", imp(&uiview_layerClass));
    register_method(g_cls_view, "initWithFrame:", imp(&uiview_initWithFrame));
    register_method(g_cls_view, "frame", imp(&uiview_frame));
    register_method(g_cls_view, "bounds", imp(&uiview_bounds));
    register_method(g_cls_view, "setFrame:", imp(&uiview_setFrame));
    register_method(g_cls_view, "setBounds:", imp(&uiview_setBounds));
    register_method(ui_window, "frame", imp(&uiwindow_bounds));
    register_method(ui_window, "bounds", imp(&uiwindow_bounds));
    register_method(g_cls_view, "layer", imp(&uiview_layer));
    register_method(g_cls_view, "contentScaleFactor", imp(&uiview_scale));
    register_method(g_cls_view, "setContentScaleFactor:", imp(&uiview_setScale));
    register_method(g_cls_view, "safeAreaInsets", imp(+[](objc::ObjcObject*, objc::SEL) -> Insets { return {0, 0, 0, 0}; }));
    register_method(g_cls_view, "setMultipleTouchEnabled:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_view, "isMultipleTouchEnabled", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_view, "setExclusiveTouch:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_view, "setUserInteractionEnabled:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_view, "isUserInteractionEnabled", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_view, "setOpaque:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_view, "setBackgroundColor:", imp(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    register_method(g_cls_view, "setAlpha:", imp(+[](objc::ObjcObject*, objc::SEL, double) {}));
    register_method(g_cls_view, "setContentMode:", imp(+[](objc::ObjcObject*, objc::SEL, int64_t) {}));
    register_method(g_cls_view, "setClipsToBounds:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_view, "setNeedsLayout", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(g_cls_view, "layoutIfNeeded", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(g_cls_view, "setNeedsDisplay", imp(+[](objc::ObjcObject*, objc::SEL) {}));

    // UIViewController
    register_method(g_cls_vc, "view", imp(&vc_view));
    register_method(g_cls_vc, "setView:", imp(&vc_setView));
    register_method(g_cls_vc, "loadView", imp(&vc_loadView));
    register_method(g_cls_vc, "isViewLoaded", imp(&vc_isViewLoaded));
    register_method(g_cls_vc, "init", imp(+[](objc::ObjcObject* s, objc::SEL) -> void* { return s; }));
    register_method(g_cls_vc, "initWithNibName:bundle:", imp(+[](objc::ObjcObject* s, objc::SEL, void*, void*) -> void* { return s; }));
    register_method(g_cls_vc, "supportedInterfaceOrientations", imp(+[](objc::ObjcObject*, objc::SEL) -> uint64_t { return 24; }));
    register_method(g_cls_vc, "shouldAutorotate", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_vc, "prefersStatusBarHidden", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_vc, "prefersHomeIndicatorAutoHidden", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    register_method(g_cls_vc, "viewDidLoad", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(g_cls_vc, "viewWillAppear:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_vc, "viewDidAppear:", imp(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    register_method(g_cls_vc, "viewWillLayoutSubviews", imp(+[](objc::ObjcObject*, objc::SEL) {}));
    register_method(g_cls_vc, "viewDidLayoutSubviews", imp(+[](objc::ObjcObject*, objc::SEL) {}));

    // UIWindow
    register_method(ui_window, "initWithFrame:", imp(&uiwindow_initWithFrame));
    register_method(ui_window, "setRootViewController:", imp(&uiwindow_setRoot));
    register_method(ui_window, "rootViewController", imp(&uiwindow_root));
    register_method(ui_window, "makeKeyAndVisible", imp(&uiwindow_makeKeyAndVisible));
    register_method(ui_window, "setWindowLevel:", imp(+[](objc::ObjcObject*, objc::SEL, double) {}));
    register_method(ui_window, "screen", imp(+[](objc::ObjcObject*, objc::SEL) -> void* { return screen_main(nullptr, nullptr); }));
    register_method(ui_window, "safeAreaInsets", imp(+[](objc::ObjcObject*, objc::SEL) -> Insets { return {0, 0, 0, 0}; }));

    // CADisplayLink
    g_cls_link = ensure_class("CADisplayLink", nsobj, sizeof(LinkObj));
    register_class_method(g_cls_link, "displayLinkWithTarget:selector:", imp(&link_make));
    register_method(g_cls_link, "mlrDisplayLinkFire:", imp(&link_fire));
    register_method(g_cls_link, "addToRunLoop:forMode:", imp(&link_add));
    register_method(g_cls_link, "removeFromRunLoop:forMode:", imp(&link_remove));
    register_method(g_cls_link, "invalidate", imp(&link_invalidate));
    register_method(g_cls_link, "setPaused:", imp(+[](objc::ObjcObject* s, objc::SEL, bool p) { static_cast<LinkObj*>(s)->paused = p; }));
    register_method(g_cls_link, "isPaused", imp(+[](objc::ObjcObject* s, objc::SEL) -> bool { return static_cast<LinkObj*>(s)->paused; }));
    register_method(g_cls_link, "setPreferredFramesPerSecond:", imp(&link_setFps));
    register_method(g_cls_link, "preferredFramesPerSecond", imp(+[](objc::ObjcObject* s, objc::SEL) -> int64_t { return static_cast<LinkObj*>(s)->fps; }));
    register_method(g_cls_link, "setPreferredFrameRateRange:", imp(&link_setRange));
    register_method(g_cls_link, "timestamp", imp(+[](objc::ObjcObject* s, objc::SEL) -> double { return static_cast<LinkObj*>(s)->ts; }));
    register_method(g_cls_link, "targetTimestamp", imp(+[](objc::ObjcObject* s, objc::SEL) -> double {
        auto* l = static_cast<LinkObj*>(s);
        return l->ts + l->dur;
    }));
    register_method(g_cls_link, "duration", imp(+[](objc::ObjcObject* s, objc::SEL) -> double { return static_cast<LinkObj*>(s)->dur; }));

    // AVAudioSession: what Unity's audio asks before it opens its output
    {
        objc::ObjcClass* session = ensure_class("AVAudioSession", nsobj, sizeof(objc::ObjcObject));
        register_class_method(session, "sharedInstance",
                              imp(+[](objc::ObjcClass* k, objc::SEL) -> void* { return placeholder_of(k); }));
        register_method(session, "sampleRate", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 48000.0; }));
        register_method(session, "preferredSampleRate", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 48000.0; }));
        register_method(session, "IOBufferDuration", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 0.01; }));
        register_method(session, "outputLatency", imp(+[](objc::ObjcObject*, objc::SEL) -> double { return 0.01; }));
        register_method(session, "outputVolume", imp(+[](objc::ObjcObject*, objc::SEL) -> float { return 1.0f; }));
        register_method(session, "outputNumberOfChannels", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 2; }));
        register_method(session, "maximumOutputNumberOfChannels", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 2; }));
        register_method(session, "inputNumberOfChannels", imp(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 0; }));
        register_method(session, "isOtherAudioPlaying", imp(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
        auto ok2 = +[](objc::ObjcObject*, objc::SEL, void*, void** err) -> bool {
            if (err) *err = nullptr;
            return true;
        };
        for (const char* n : {"setCategory:error:", "setMode:error:"}) register_method(session, n, imp(ok2));
        register_method(session, "setCategory:withOptions:error:", imp(+[](objc::ObjcObject*, objc::SEL, void*, uint64_t, void** err) -> bool {
            if (err) *err = nullptr;
            return true;
        }));
        register_method(session, "setCategory:mode:options:error:", imp(+[](objc::ObjcObject*, objc::SEL, void*, void*, uint64_t, void** err) -> bool {
            if (err) *err = nullptr;
            return true;
        }));
        register_method(session, "setActive:error:", imp(+[](objc::ObjcObject*, objc::SEL, bool, void** err) -> bool {
            if (err) *err = nullptr;
            return true;
        }));
        register_method(session, "setActive:withOptions:error:", imp(+[](objc::ObjcObject*, objc::SEL, bool, uint64_t, void** err) -> bool {
            if (err) *err = nullptr;
            return true;
        }));
        for (const char* n : {"setPreferredSampleRate:error:", "setPreferredIOBufferDuration:error:"}) {
            register_method(session, n, imp(+[](objc::ObjcObject*, objc::SEL, double, void** err) -> bool {
                if (err) *err = nullptr;
                return true;
            }));
        }
    }

    // NSMapTable
    g_cls_maptable = ensure_class("NSMapTable", nsobj, sizeof(MapObj));
    for (const char* n : {"mapTableWithKeyOptions:valueOptions:"}) register_class_method(g_cls_maptable, n, imp(&map_new2));
    for (const char* n : {"strongToStrongObjectsMapTable", "weakToStrongObjectsMapTable", "strongToWeakObjectsMapTable",
                          "weakToWeakObjectsMapTable", "mapTableWithStrongToStrongObjects", "mapTableWithWeakToStrongObjects",
                          "mapTableWithStrongToWeakObjects", "mapTableWithWeakToWeakObjects"}) {
        register_class_method(g_cls_maptable, n, imp(&map_new));
    }
    register_method(g_cls_maptable, "init", imp(&map_self));
    register_method(g_cls_maptable, "initWithKeyOptions:valueOptions:capacity:", imp(&map_self3));
    register_method(g_cls_maptable, "setObject:forKey:", imp(&map_set));
    register_method(g_cls_maptable, "objectForKey:", imp(&map_get));
    register_method(g_cls_maptable, "removeObjectForKey:", imp(&map_remove));
    register_method(g_cls_maptable, "removeAllObjects", imp(&map_clear));
    register_method(g_cls_maptable, "count", imp(&map_count));

    // UIKit classes that only have to exist: gesture recognizers, bar items, colors, fonts, images
    for (const char* n : {"UIGestureRecognizer", "UIHoverGestureRecognizer", "UITapGestureRecognizer", "UILongPressGestureRecognizer",
                          "UIPanGestureRecognizer", "UIPinchGestureRecognizer", "UIRotationGestureRecognizer",
                          "UISwipeGestureRecognizer", "UIScreenEdgePanGestureRecognizer", "UIBarButtonItem"}) {
        objc::ObjcClass* c = ensure_class(n, nsobj, sizeof(objc::ObjcObject));
        register_method(c, "init", imp(&ui_self));
        register_method(c, "initWithTarget:action:", imp(&ui_self2));
        register_method(c, "initWithCustomView:", imp(&ui_self1));
        register_method(c, "initWithBarButtonSystemItem:target:action:", imp(&ui_self3));
        register_method(c, "initWithTitle:style:target:action:", imp(+[](objc::ObjcObject* s, objc::SEL, void*, int64_t, void*, void*) -> void* { return s; }));
    }
    for (const char* n : {"UIColor", "UIFont", "UIImage"}) {
        objc::ObjcClass* c = ensure_class(n, nsobj, sizeof(objc::ObjcObject));
        auto same = +[](objc::ObjcClass* k, objc::SEL) -> void* { return placeholder_of(k); };
        auto same1 = +[](objc::ObjcClass* k, objc::SEL, double) -> void* { return placeholder_of(k); };
        auto same_ref = +[](objc::ObjcClass* k, objc::SEL, void*) -> void* { return placeholder_of(k); };
        for (const char* m : {"clearColor", "blackColor", "whiteColor", "redColor", "grayColor", "darkGrayColor", "lightGrayColor"})
            register_class_method(c, m, imp(same));
        for (const char* m : {"systemFontOfSize:", "boldSystemFontOfSize:", "italicSystemFontOfSize:"})
            register_class_method(c, m, imp(same1));
        register_class_method(c, "colorWithRed:green:blue:alpha:", imp(+[](objc::ObjcClass* k, objc::SEL, double, double, double, double) -> void* { return placeholder_of(k); }));
        register_class_method(c, "colorWithWhite:alpha:", imp(+[](objc::ObjcClass* k, objc::SEL, double, double) -> void* { return placeholder_of(k); }));
        register_class_method(c, "fontWithName:size:", imp(+[](objc::ObjcClass* k, objc::SEL, void*, double) -> void* { return placeholder_of(k); }));
        register_class_method(c, "imageNamed:", imp(same_ref));
    }
    // views that only have to exist; initWithFrame: is UIView's
    for (const char* n : {"UIControl", "UITextField", "UITextView", "UIToolbar", "UILabel", "UIImageView", "UIButton",
                          "UIActivityIndicatorView", "UIScrollView"}) {
        ensure_class(n, g_cls_view, size_of(g_cls_view));
    }
    register_method(g_cls_screen, "coordinateSpace", imp(&screen_coord_space));
    register_method(g_cls_screen, "fixedCoordinateSpace", imp(&screen_coord_space));
    register_method(g_cls_screen, "convertRect:toCoordinateSpace:", imp(&coord_identity));
    register_method(g_cls_screen, "convertRect:fromCoordinateSpace:", imp(&coord_identity));
    register_method(g_cls_screen, "convertPoint:toCoordinateSpace:", imp(&coord_identity_pt));
    register_method(g_cls_screen, "convertPoint:fromCoordinateSpace:", imp(&coord_identity_pt));
    register_method(g_cls_screen, "setCurrentMode:", imp(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    register_method(g_cls_screen, "setOverscanCompensation:", imp(+[](objc::ObjcObject*, objc::SEL, int64_t) {}));

    // NSBundle.bundlePath of an iOS app
    if (objc::ObjcClass* bundle = find_class("NSBundle")) {
        auto it = bundle->methods.find(std::string_view("bundlePath"));
        if (it != bundle->methods.end()) g_orig_bundle_path = it->second;
        register_method(bundle, "bundlePath", imp(&nsbundle_bundlePath));
    }
    if (objc::ObjcClass* disk = find_class("MLRDiskBundle")) {
        register_method(disk, "load", imp(&dbundle_load));
        register_method(disk, "loadAndReturnError:", imp(&dbundle_loadError));
        register_method(disk, "preflightAndReturnError:", imp(&dbundle_loadError));
        register_method(disk, "isLoaded", imp(&dbundle_isLoaded));
        register_method(disk, "principalClass", imp(&dbundle_principalClass));
    } else {
        MLR_LOGW(kTag, "MLRDiskBundle is not registered: -[NSBundle load] of a framework in the app stays NO");
    }
    if (plist_says_ios(app_bundle_dir())) enable_ios_bundle();

    // C symbols and constants
    machlator::darwin::set_dlsym_override("GameKitWrapper", &gamekit_lookup);
    resolver.register_host_library_symbol("UIKit", "_UIApplicationMain", reinterpret_cast<void*>(&ui_application_main));
    // With the real Swift runtime (Xcode's back-deployment libraries, SwiftRuntime/ next to the executable) none of the
    // stand-ins below is registered: a registered symbol would win over the library's own.
    if (::access((app_bundle_dir() + "/Contents/MacOS/SwiftRuntime/libswiftCore.dylib").c_str(), F_OK) != 0)
    {
        auto sw = [&](const char* name, void* fn) { resolver.register_host_library_symbol("libswiftCore.dylib", name, fn); };
        sw("_swift_allocObject", reinterpret_cast<void*>(&sw_allocObject));
        sw("_swift_initStackObject", reinterpret_cast<void*>(&sw_initObject));
        sw("_swift_initStaticObject", reinterpret_cast<void*>(&sw_initObject));
        for (const char* n : {"_swift_retain", "_swift_bridgeObjectRetain", "_swift_errorRetain", "_swift_unknownObjectRetain",
                              "_swift_nonatomic_retain"}) sw(n, reinterpret_cast<void*>(&sw_identity));
        for (const char* n : {"_swift_retain_n", "_swift_unknownObjectRetain_n", "_swift_bridgeObjectRetain_n"})
            sw(n, reinterpret_cast<void*>(&sw_identity_n));
        for (const char* n : {"_swift_release", "_swift_bridgeObjectRelease", "_swift_errorRelease", "_swift_unknownObjectRelease",
                              "_swift_setDeallocating", "_swift_nonatomic_release"}) sw(n, reinterpret_cast<void*>(&sw_nop1));
        for (const char* n : {"_swift_release_n", "_swift_unknownObjectRelease_n", "_swift_bridgeObjectRelease_n"})
            sw(n, reinterpret_cast<void*>(&sw_nop_n));
        for (const char* n : {"_swift_deallocObject", "_swift_deallocClassInstance"}) sw(n, reinterpret_cast<void*>(&sw_nop3));
        sw("_swift_isUniquelyReferenced_nonNull_native", reinterpret_cast<void*>(&sw_unique));
        sw("_swift_slowAlloc", reinterpret_cast<void*>(&sw_slowAlloc));
        sw("_swift_slowDealloc", reinterpret_cast<void*>(&sw_slowDealloc));
        sw("_swift_beginAccess", reinterpret_cast<void*>(&sw_beginAccess));
        sw("_swift_endAccess", reinterpret_cast<void*>(&sw_endAccess));
        sw("_swift_once", reinterpret_cast<void*>(&sw_once));
        for (const char* n : {"_swift_getInitializedObjCClass", "_swift_getObjCClassMetadata", "_swift_getObjCClassFromMetadata"})
            sw(n, reinterpret_cast<void*>(&sw_identity));
        for (const char* n : {"_swift_getTypeByMangledNameInContext", "_swift_getTypeByMangledNameInContext2",
                              "_swift_getTypeByMangledNameInContextInMetadataState",
                              "_swift_getTypeByMangledNameInContextInMetadataState2"})
            sw(n, reinterpret_cast<void*>(&sw_typeByMangledName));
    }
    resolver.register_host_library_symbol("Foundation", "_NSStringFromClass", reinterpret_cast<void*>(&ui_NSStringFromClass));
    resolver.register_host_library_symbol("libSystem.B.dylib", "_NXGetLocalArchInfo", reinterpret_cast<void*>(&ui_NXGetLocalArchInfo));
    resolver.register_host_library_symbol("libSystem.B.dylib", "_vm_map", reinterpret_cast<void*>(&ui_vm_map));
    resolver.register_host_library_symbol("libSystem.B.dylib", "_getsectiondata", reinterpret_cast<void*>(&ui_getsectiondata));
    resolver.register_host_library_symbol("UIKit", "_UIAccessibilityIsVoiceOverRunning", reinterpret_cast<void*>(&ui_false_fn));
    resolver.register_host_library_symbol("UIKit", "_UIAccessibilityIsReduceMotionEnabled", reinterpret_cast<void*>(&ui_false_fn));
    resolver.register_host_library_symbol("UIKit", "_UIAccessibilityPostNotification", reinterpret_cast<void*>(&ui_noop_fn));
    for (const char* name : {"UIApplicationDidBecomeActiveNotification", "UIApplicationWillResignActiveNotification",
                             "UIApplicationDidEnterBackgroundNotification", "UIApplicationWillEnterForegroundNotification",
                             "UIApplicationWillTerminateNotification", "UIApplicationDidFinishLaunchingNotification",
                             "UIApplicationDidReceiveMemoryWarningNotification", "UIDeviceOrientationDidChangeNotification",
                             "UIApplicationDidChangeStatusBarOrientationNotification", "UIScreenDidConnectNotification",
                             "UIScreenDidDisconnectNotification", "UIKeyboardWillShowNotification",
                             "UIKeyboardWillHideNotification", "UIKeyboardDidShowNotification",
                             "UIKeyboardDidHideNotification", "UIKeyboardWillChangeFrameNotification"}) {
        auto** slot = new void*(cf_make_string(name));
        resolver.register_host_library_symbol("UIKit", std::string("_") + name, slot);
    }
    MLR_LOGI(kTag, "UIKit shims registered (UIApplicationMain, UIApplication, UIWindow, UIView, UIViewController, UIScreen, "
             "UIDevice, UITouch, UIEvent)");
}

}  // namespace machlator::frameworks
