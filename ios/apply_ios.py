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

LIB = 'android-app/src/main/kotlin/com/K1rAQu/Machlator/LibraryActivity.kt'
ipa_dialog = '''            // An iOS app package (.ipa): unpack it into the same layout, then scan the folder again.
            val ipas = runCatching {
                folder.walkTopDown().maxDepth(2).filter { it.isFile && it.name.endsWith(".ipa", ignoreCase = true) }.take(8).toList()
            }.getOrDefault(emptyList())
            if (ipas.isNotEmpty()) {
                AlertDialog.Builder(this)
                    .setTitle(tr("An iOS app package is here", "Здесь лежит пакет iOS-приложения", "Тут лежить пакет iOS-застосунку"))
                    .setItems(ipas.map { "${it.name} · ${sizeText(it.length())}" }.toTypedArray()) { _, i -> installIpa(ipas[i], folder) }
                    .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                    .show()
                return
            }
'''
edit(LIB, 'launcher: offer .ipa files', 'installIpa(ipas[i], folder)', insert_before(
    r'[ \t]*AlertDialog\.Builder\(this\)\s*\.setTitle\(tr\("No games found"', ipa_dialog))
install_fn = '''    /** Unpacks an iOS app package next to itself (IpaInstaller) and scans the folder, which then holds a <Name>.app. */
    private fun installIpa(ipa: File, folder: File) {
        val dialog = AlertDialog.Builder(this)
            .setTitle(tr("Unpacking the iOS app", "Распаковка iOS-приложения", "Розпакування iOS-застосунку"))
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
                        .setTitle(tr("This package cannot be used", "Этот пакет нельзя использовать", "Цей пакет не можна використати"))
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

if failed:
    print('\nFAILED edits:', ', '.join(failed)); sys.exit(1)
print('\niOS support applied.')
