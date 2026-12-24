#!/usr/bin/env python3
"""Adds iOS app support to a Machlator checkout. Run from the repository root:  python3 ios/apply_ios.py
Edits are found by function / symbol names, not by line numbers, so they survive upstream changes; each one reports
APPLIED, ALREADY or FAILED. Any FAILED edit makes the script exit with an error (nothing is half-hidden)."""
import re, shutil, sys
from pathlib import Path

root = Path('.')
here = Path(__file__).resolve().parent
failed = []

def read(p): return (root / p).read_text(encoding='utf-8')
def write(p, s): (root / p).write_text(s, encoding='utf-8')

def edit(path, name, marker, fn):
    s = read(path)
    if marker in s:
        print(f'ALREADY  {name}'); return
    new = fn(s)
    if new is None or new == s:
        print(f'FAILED   {name}  ({path})'); failed.append(name); return
    write(path, new); print(f'APPLIED  {name}')

def insert_after(pattern, text, flags=0):
    def f(s):
        m = re.search(pattern, s, flags)
        return s[:m.end()] + text + s[m.end():] if m else None
    return f

def insert_before(pattern, text, flags=0):
    def f(s):
        m = re.search(pattern, s, flags)
        return s[:m.start()] + text + s[m.start():] if m else None
    return f

# --- new files
for src, dst in (('uikit_shims.cpp', 'runtime/frameworks/uikit_shims.cpp'),
                 ('IpaInstaller.kt', 'android-app/src/main/kotlin/com/K1rAQu/Machlator/IpaInstaller.kt')):
    shutil.copyfile(here / src, root / dst); print(f'COPIED   {dst}')

HPP = 'runtime/frameworks/frameworks_core.hpp'
CPP = 'runtime/frameworks/frameworks_core.cpp'
edit(HPP, 'header declarations', 'register_uikit_shims', insert_after(
    r'void register_core_haptics\(loader::SymbolResolver& resolver\);\n',
    '''
// iOS apps (uikit_shims.cpp): UIApplicationMain and the UIKit classes on top of the AppKit shims.
void register_uikit_shims(loader::SymbolResolver& resolver);
bool uikit_active();                            // UIApplicationMain has been called
void uikit_touch(int id, int phase, float nx, float ny);  // any thread: one finger (phase 0 began, 1 moved, 3 ended, 4 cancelled), 0..1
void uikit_note_pointer(float nx, float ny);    // any thread: the Android pointer, 0..1 from the top left
void uikit_note_button(int button, bool down);  // any thread: the left button is a finger touching the screen
void uikit_pump();                              // main thread, every turn of the run loop: delivers queued touches
void uikit_app_focus(bool active);              // main thread: UIApplicationDelegate active / background callbacks
'''))

edit(CPP, 'nsapp_finishLaunching skips for UIKit apps', 'if (uikit_active()) return;  // an iOS app', insert_after(
    r'void nsapp_finishLaunching\(objc::ObjcObject\*, objc::SEL\) \{\n',
    '    if (uikit_active()) return;  // an iOS app: UIApplicationMain did the launching (UIApplicationDelegate)\n'))
edit(CPP, 'focus -> UIApplicationDelegate callbacks', 'uikit_app_focus(change > 0)', insert_before(
    r'\n[ \t]*if \(!change \|\| !w\) return;',
    '\n    if (change) uikit_app_focus(change > 0);'))
edit(CPP, 'touch pump in NSApplication run loop', 'uikit_pump();\n        // -[NSApplication run]', insert_after(
    r'quit_after_last_window\(\);\s*quit_if_asked_on_main\(\);\s*tick_run_loop_timers\(\);\n',
    '        uikit_pump();\n'))
edit(CPP, 'touch pump in nextEvent', 'tick_run_loop_timers();\n        uikit_pump();\n    }', insert_after(
    r'if \(!s_mid_pump\) \{\s*quit_if_asked_on_main\(\);\s*tick_run_loop_timers\(\);\n',
    '        uikit_pump();\n'))
edit(CPP, 'pointer -> touch (absolute)', 'uikit_note_pointer(nx, ny);\n    if (!std::isfinite(nx) || !std::isfinite(ny)) return;', insert_after(
    r'void push_mouse_move_absolute\(float nx, float ny\) \{\n',
    '    uikit_note_pointer(nx, ny);\n'))
edit(CPP, 'pointer -> touch (relative with position)', 'uikit_note_pointer(nx, ny);\n    if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(dnx)', insert_after(
    r'void push_mouse_pointer\(float nx, float ny, float dnx, float dny\) \{\n',
    '    uikit_note_pointer(nx, ny);\n'))
edit(CPP, 'button -> touch', 'uikit_note_button(button, down);', insert_after(
    r'void push_mouse_button\(int button, bool down\) \{\n',
    '    uikit_note_button(button, down);\n'))
edit('runtime/frameworks/darwin_compat_shims.cpp', 'register UIKit shims', 'register_uikit_shims(resolver);', insert_after(
    r'[ \t]*register_core_haptics\(resolver\);\n', '    register_uikit_shims(resolver);\n'))
edit('android-app/CMakeLists.txt', 'CMake source list', 'uikit_shims.cpp', insert_after(
    r'[ \t]*"\$\{RUNTIME_DIR\}/frameworks/core_haptics\.cpp"\n', '    "${RUNTIME_DIR}/frameworks/uikit_shims.cpp"\n'))


edit('runtime/darwin/darwin_errno_fs.cpp', 'path remap for iOS bundles (declaration)', 'uikit_remap_path(const std::string& path);', insert_after(
    r'#include "sd_reads\.hpp"\n',
    '\nnamespace machlator::frameworks { std::string uikit_remap_path(const std::string& path); }\n'))
edit('runtime/darwin/darwin_errno_fs.cpp', 'path remap for iOS bundles (use)', 'p = machlator::frameworks::uikit_remap_path(p);', insert_before(
    r'[ \t]*auto ends_with_ci = \[&\]\(const char\* suffix\) \{',
    '    p = machlator::frameworks::uikit_remap_path(p);  // an iOS app: bundlePath/Frameworks is next to the executable\n'))

# --- GameKitWrapper (a Swift plugin) is linked by UnityFramework, not looked up by dlsym: do not map it, so what UnityFramework
# imports from it becomes the runtime's zero-returning stubs (the same as for a crash reporter library, which is "as if absent").
edit('runtime/loader/dyld_compat.cpp', 'skip mapping GameKitWrapper', 'a Swift plugin without a Swift runtime', insert_before(
    r'[ \t]*if \(is_crash_reporter\(dep\.name\)\) \{',
    '''        // Unity's Apple plugins (GameKitWrapper, CoreHapticsWrapper, GameControllerWrapper ...) are Swift frameworks named
        // <Something>Wrapper; there is no Swift runtime here, so their objects are nil and their first field read faults.
        // Ad and analytics SDKs that an iOS game links: Swift and web views that cannot run here (HeadOn). Not mapped, so
        // what the game imports from them becomes the runtime's zero-returning stubs and no ad is shown.
        if (const std::string sdk = dylib_basename(dep.name);
            dep.name.rfind("@rpath/", 0) == 0 &&
            (sdk == "AppLovinSDK" || sdk == "HyprMX" || sdk == "InMobiSDK" || sdk == "TenjinSDK" || sdk == "LofeltHaptics" ||
             sdk == "FBAEMKit" || sdk.rfind("FBSDK", 0) == 0)) {
            MLR_LOGI(kTag, "Bundled dylib %s is an ad / analytics / haptics SDK that cannot run here: not mapped, as if absent",
                     dep.name.c_str());
            continue;
        }
        if (const std::string swift_plugin = dylib_basename(dep.name);
            swift_plugin.size() > 7 && swift_plugin.compare(swift_plugin.size() - 7, 7, "Wrapper") == 0 &&
            dep.name.find("/Frameworks/") == std::string::npos && dep.name.rfind("@rpath/", 0) == 0) {
            MLR_LOGI(kTag, "Bundled dylib %s is a Swift plugin without a Swift runtime (Game Center, haptics, controllers): not mapped, "
                     "as if absent", dep.name.c_str());
            continue;
        }
'''))

GR = 'runtime/game/game_runner.cpp'
edit(GR, 'game runner: image patch declaration', 'void uikit_patch_image(machlator::loader::LoadedImage& img);', insert_before(
    r'\nnamespace machlator::game \{\n',
    '\nnamespace machlator::frameworks { void uikit_patch_image(machlator::loader::LoadedImage& img); }\n'))
edit(GR, 'game runner: patch UnityFramework when mapped', 'frameworks::uikit_patch_image(img);', insert_after(
    r'dyld\.set_image_mapped_hook\(\[cfg\]\(loader::LoadedImage& img\) \{[^\n]*\n',
    '        frameworks::uikit_patch_image(img);  // an iOS build of Unity: a Swift entry point that cannot run here\n'))

# --- the device an iOS game sees: Unity picks DPI and layout by hw.machine ("arm64" reads as an unknown, tablet-like device)
SY = 'runtime/darwin/darwin_sysctl_env.cpp'
edit(SY, 'sysctl: iOS declaration', 'bool uikit_ios_bundle();', insert_before(
    r'\nnamespace machlator::darwin',
    '\nnamespace machlator::frameworks { bool uikit_ios_bundle(); }\n'))
edit(SY, 'sysctl: hw.machine of an iPhone', '"iPhone17,3"', lambda s: s.replace(
    'return write_sysctl_str(oldp, oldlenp, "arm64");\n    }\n    if (k == "hw.model") {\n        return write_sysctl_str(oldp, oldlenp, "Mac14,2");',
    'return write_sysctl_str(oldp, oldlenp, machlator::frameworks::uikit_ios_bundle() ? "iPhone17,3" : "arm64");\n    }\n    if (k == "hw.model") {\n        return write_sysctl_str(oldp, oldlenp, machlator::frameworks::uikit_ios_bundle() ? "D47AP" : "Mac14,2");', 1))

# --- HeadOn imports hundreds of Swift data symbols: 4096 zeroed slots ran out (7842 "Data slot region full" lines)
edit('runtime/core/trampoline_pool.cpp', 'more data slots for unresolved imports', 'kDataSlots = 32768', lambda s: s.replace(
    'constexpr size_t kDataSlots = 4096;', 'constexpr size_t kDataSlots = 32768;', 1))

# --- Info.plist of an iOS bundle: bundlePath is Contents/Resources, the plist is one level up
CS = 'runtime/frameworks/darwin_compat_shims.cpp'
edit(CS, 'Info.plist of an iOS bundle', 'bundle.ends_with("/Contents/Resources")', lambda s: s.replace(
    'const std::string path = bundle + "/Contents/Info.plist";',
    'const std::string path = bundle.ends_with("/Contents/Resources") ? bundle + "/../Info.plist" : bundle + "/Contents/Info.plist";'))

# --- Firebase (statically linked into UnityFramework): its +load raises because the runtime does not see the FIRLibrary
# conformance that a category declares; the exception aborted the game (Suzy Cube). Log and go on for that one reason.
edit('runtime/frameworks/frameworks_core_extra.inl', 'Firebase registration exception is not fatal', 'find("FIRLibrary")', insert_before(
    r'    MLR_LOGE\(kTag, "\+\[NSException raise:%s format:\]',
    """    if (const std::string why = ns_format(cf_string_utf8(fmt).c_str(), va); why.find("FIRLibrary") != std::string::npos) {
        MLR_LOGW(kTag, "Firebase component registration raised (ignored): %s", why.c_str());
        return;
    }
"""))

# --- the real Swift runtime: libswift*.dylib from Xcode (ios/swiftrt/, fetched by the workflow on a macOS runner)
edit('runtime/loader/dyld_compat.cpp', 'load the real Swift runtime', '/SwiftRuntime/', insert_before(
    r'        if \(is_apple_system_path\(dep\.name\)\) \{\n',
    """        if ((dep.name.rfind("/usr/lib/swift/libswift", 0) == 0 || dep.name.rfind("@rpath/libswift", 0) == 0) &&
            !executable_dir_.empty()) {
            const std::string real = executable_dir_ + "/SwiftRuntime/" + dylib_basename(dep.name);
            if (std::filesystem::exists(real)) {
                const std::string name = dylib_basename(real);
                std::string e;
                if (!loading_.count(name) && !by_basename_.count(name) && !load_image_locked(real, e, run_inits)) {
                    MLR_LOGE(kTag, "Swift runtime library %s did not load: %s", real.c_str(), e.c_str());
                }
                continue;
            }
        }
"""))
edit('tools/build_apk.py', 'APK carries the Swift runtime', '"swiftrt"', lambda s: re.sub(
    r'\n([ \t]*)\(WORK / "assets" / "licenses"\)\.mkdir\(parents=True\)\n',
    lambda m: m.group(0) + m.group(1) + 'if Path("ios/swiftrt").is_dir():\n' + m.group(1) + '    shutil.copytree("ios/swiftrt", WORK / "assets" / "swiftrt")\n', s, count=1))

LIB = 'android-app/src/main/kotlin/com/K1rAQu/Machlator/LibraryActivity.kt'
ipa_dialog = '''            // An iOS app package (.ipa): unpack it into the same layout, then scan the folder again.
            val ipas = runCatching {
                folder.walkTopDown().maxDepth(2).filter { it.isFile && it.name.endsWith(".ipa", ignoreCase = true) }.take(8).toList()
            }.getOrDefault(emptyList())
            if (ipas.isNotEmpty()) {
                AlertDialog.Builder(this)
                    .setTitle("Здесь лежит пакет iOS-приложения")
                    .setItems(ipas.map { "${it.name} · ${sizeText(it.length())}" }.toTypedArray()) { _, i -> installIpa(ipas[i], folder) }
                    .setNegativeButton("Отмена", null)
                    .show()
                return
            }
'''
edit(LIB, 'launcher: offer .ipa files', 'installIpa(ipas[i], folder)', insert_before(
    r'[ \t]*AlertDialog\.Builder\(this\)\s*\.setTitle\((?:tr\("No games found"|str\(R\.string\.no_games_found\))', ipa_dialog))
install_fn = '''    /** Unpacks an iOS app package next to itself (IpaInstaller) and scans the folder, which then holds a <Name>.app. */
    private fun installIpa(ipa: File, folder: File) {
        val dialog = AlertDialog.Builder(this)
            .setTitle("Распаковка iOS-приложения")
            .setMessage(ipa.name)
            .setCancelable(false)
            .show()
        Thread {
            val result = runCatching { IpaInstaller.install(ipa, folder) }
            runOnUiThread {
                if (dialog.isShowing) dialog.dismiss()
                if (isFinishing || isDestroyed) return@runOnUiThread
                result.onSuccess { scanFolder(folder) }.onFailure { e ->
                    AlertDialog.Builder(this)
                        .setTitle("Этот пакет нельзя использовать")
                        .setMessage(e.message ?: e.toString())
                        .setPositiveButton("OK", null)
                        .show()
                }
            }
        }.start()
    }

'''
def add_fn(s):
    m = re.search(r'\n([ \t]*)private fun addBundles\(', s)
    if not m: return None
    at = m.start() + 1
    before = s[:at].rstrip('\n')
    if before.endswith('*/'):                       # keep the KDoc with its function
        at = before.rfind('/**')
        at = s.rfind('\n', 0, at) + 1
    return s[:at] + install_fn + s[at:]
edit(LIB, 'launcher: installIpa()', 'private fun installIpa(', add_fn)


# --- multitouch for iOS games: JNI + Kotlin
edit('android-app/src/main/cpp/jni_bridge.cpp', 'JNI nativeTouch', 'MachlatorJni_nativeTouch', insert_after(
    r'machlator::frameworks::push_mouse_button\(static_cast<int>\(button\), down == JNI_TRUE\);\n\}\n',
    '''
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeTouch(JNIEnv* /*env*/, jclass /*clazz*/, jint id, jint phase, jfloat nx, jfloat ny) {
    machlator::frameworks::uikit_touch(static_cast<int>(id), static_cast<int>(phase), nx, ny);
}
'''))
edit('android-app/src/main/kotlin/com/K1rAQu/Machlator/MachlatorJni.kt', 'Kotlin nativeTouch', 'fun nativeTouch(', insert_after(
    r'external fun nativeMouseButton\(button: Int, down: Boolean\)\n',
    '''
    /** An iOS game: one finger as a UITouch. phase 0 began, 1 moved, 3 ended, 4 cancelled; nx, ny a fraction of the picture. */
    @JvmStatic
    external fun nativeTouch(id: Int, phase: Int, nx: Float, ny: Float)
'''))

CV = 'android-app/src/main/kotlin/com/K1rAQu/Machlator/ControlsView.kt'
edit(CV, 'ControlsView: iosTouch flag', 'var iosTouch = false', insert_before(
    r'[ \t]*var onGearTap: \(\(\) -> Unit\)\? = null',
    '''    /**
     * An iOS game: the screen is its touch screen. No pad is drawn (only the gear stays), every finger goes to the game as its
     * own touch (MachlatorJni.nativeTouch), except one that begins on the gear.
     */
    var iosTouch = false
'''))
edit(CV, 'ControlsView: touches -> game', 'iosTouchEvent(ev)', lambda s: re.sub(
    r'(\n[ \t]*)controlTouch\(ev\)(\n[ \t]*// The countdown to the fade)',
    r'\1if (iosTouch) iosTouchEvent(ev) else controlTouch(ev)\2', s, count=1) if 'iosTouchEvent(ev)' not in s else None)
edit(CV, 'ControlsView: draw only the gear', 'if (iosTouch && !editing &&', insert_after(
    r'[ \t]*if \([^\n]*!engine\.shown\(it\)[^\n]*\) continue\n',
    '                if (iosTouch && !editing && it.el.bind != ControlElement.Bind.SETTINGS) continue\n'))
ios_fn = '''    private val iosGame = HashSet<Int>()  // pointer ids that went to the game (the others belong to the gear)

    private fun iosTouchEvent(ev: MotionEvent) {
        val now = SystemClock.uptimeMillis()
        fun send(i: Int, phase: Int) {
            val p = toGame?.invoke(ev.getX(i), ev.getY(i)) ?: PointF(ev.getX(i) / width.coerceAtLeast(1), ev.getY(i) / height.coerceAtLeast(1))
            MachlatorJni.nativeTouch(ev.getPointerId(i), phase, p.x.coerceIn(0f, 1f), p.y.coerceIn(0f, 1f))
        }
        fun onGear(x: Float, y: Float) = engine.items.any { it.el.bind == ControlElement.Bind.SETTINGS && it.hit(x, y, engine.unit) }
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = ev.actionIndex
                if (ev.actionMasked == MotionEvent.ACTION_DOWN) requestUnbufferedDispatch(ev)
                if (onGear(ev.getX(i), ev.getY(i))) {
                    engine.pointerDown(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
                } else {
                    iosGame.add(ev.getPointerId(i))
                    send(i, 0)
                }
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until ev.pointerCount) {
                if (ev.getPointerId(i) in iosGame) send(i, 1) else engine.pointerMove(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val i = ev.actionIndex
                if (iosGame.remove(ev.getPointerId(i))) send(i, 3) else engine.pointerUp(ev.getPointerId(i), ev.getX(i), ev.getY(i), now)
            }
            MotionEvent.ACTION_CANCEL -> {
                for (i in 0 until ev.pointerCount) if (ev.getPointerId(i) in iosGame) send(i, 4)
                iosGame.clear()
                engine.syncPointers(IntArray(0), now)
            }
        }
        schedule()
        invalidate()
    }

'''
def add_ios_fn(s):
    if 'private fun iosTouchEvent' in s: return None
    m = re.search(r'\n([ \t]*)/\*\* Neutral state to the game: keys, buttons, latches and sticks released\. \*/', s)
    if not m: return None
    return s[:m.start()+1] + ios_fn + s[m.start()+1:]
edit(CV, 'ControlsView: iosTouchEvent()', 'private fun iosTouchEvent', add_ios_fn)

GA = 'android-app/src/main/kotlin/com/K1rAQu/Machlator/GameActivity.kt'
edit(GA, 'GameActivity: an iOS bundle turns iosTouch on', 'controlsView.iosTouch', insert_after(
    r'[ \t]*controlsView = ControlsView\(this\)\n',
    '''        controlsView.iosTouch = runCatching {
            val app = intent.getStringExtra(EXTRA_APP_BUNDLE)
            app != null && String(java.io.File(app, "Contents/Info.plist").readBytes(), Charsets.ISO_8859_1).let {
                it.contains("iphoneos") || it.contains("UIDeviceFamily")
            }
        }.getOrDefault(false)
        if (controlsView.iosTouch) runCatching {  // the runtime reads Info.plist as XML; iOS ships it binary
            intent.getStringExtra(EXTRA_APP_BUNDLE)?.let { IpaInstaller.ensureXmlPlist(java.io.File(it, "Contents/Info.plist")) }
        }
        if (controlsView.iosTouch) runCatching {  // the Swift runtime libraries of the APK, next to the game's executable
            val dir = java.io.File(intent.getStringExtra(EXTRA_APP_BUNDLE) ?: return@runCatching, "Contents/MacOS/SwiftRuntime")
            val names = assets.list("swiftrt").orEmpty()
            if (names.isNotEmpty()) dir.mkdirs()
            for (name in names) {
                val out = java.io.File(dir, name)
                val size = assets.open("swiftrt/$name").use { it.available().toLong() }
                if (out.length() != size) assets.open("swiftrt/$name").use { input -> out.outputStream().use { input.copyTo(it) } }
            }
        }
'''))

if failed:
    print('\nFAILED edits:', ', '.join(failed)); sys.exit(1)
print('\niOS support applied.')
