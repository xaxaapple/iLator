package com.K1rAQu.Machlator

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.util.zip.ZipFile

/**
 * Turns an iOS app package (.ipa, a zip with Payload/<Name>.app) into a folder the launcher already understands:
 * <Name>.app/Contents/{Info.plist, MacOS/<exe>, MacOS/Frameworks/..., Resources/...}.
 *
 *  - Info.plist                  -> Contents/Info.plist
 *  - the executable              -> Contents/MacOS/<exe>
 *  - Frameworks/                 -> Contents/MacOS/Frameworks  (the binary's rpath is @executable_path/Frameworks)
 *  - everything else (Data/ ...) -> Contents/Resources  (the runtime treats Resources as the iOS bundle root)
 *
 * No Android classes here. A package whose binaries are still FairPlay-encrypted (LC_ENCRYPTION_INFO cryptid != 0) is
 * refused with a message: this installer does not decrypt anything.
 */
object IpaInstaller {
    class IpaException(message: String) : IOException(message)

    class Result(val appDir: File, val executable: String, val bundleId: String?, val bytes: Long)

    private const val SKIP_PREFIX_1 = "_CodeSignature/"
    private const val SKIP_PREFIX_2 = "SC_Info/"

    fun install(
        ipa: File,
        destParent: File,
        progress: (done: Long, total: Long) -> Unit = { _, _ -> },
        cancelled: () -> Boolean = { false }
    ): Result {
        ZipFile(ipa).use { zip ->
            val entries = zip.entries().toList().filter { !it.isDirectory }
            val apps = entries.mapNotNull { e ->
                val m = Regex("^Payload/([^/]+\\.app)/").find(e.name)
                m?.groupValues?.get(1)
            }.distinct()
            if (apps.isEmpty()) throw IpaException("no Payload/<Name>.app in this file: it is not an iOS app package")
            val appName = apps.first()
            val prefix = "Payload/$appName/"

            val plistEntry = zip.getEntry(prefix + "Info.plist")
                ?: throw IpaException("the package has no Info.plist")
            val plist = Plist.parseDict(zip.getInputStream(plistEntry).use { it.readBytes() })
            val exe = (plist["CFBundleExecutable"] as? String)?.trim().orEmpty()
            if (exe.isEmpty()) throw IpaException("Info.plist names no executable (CFBundleExecutable)")
            val exeEntry = zip.getEntry(prefix + exe)
                ?: throw IpaException("the executable $exe is not in the package")
            val bundleId = plist["CFBundleIdentifier"] as? String

            // The encryption flag first: nothing is written for a package that cannot run.
            if (encrypted(zip.getInputStream(exeEntry).use { it.readNBytes(1 shl 16) })) throw encryptedError(exe)
            for (e in entries) {
                val rel = e.name.removePrefix(prefix)
                if (!e.name.startsWith(prefix) || !rel.startsWith("Frameworks/") || e.size < 4096) continue
                val parts = rel.split('/')
                if (parts.size == 3 && parts[1].endsWith(".framework") && parts[2] == parts[1].removeSuffix(".framework")) {
                    if (encrypted(zip.getInputStream(e).use { it.readNBytes(1 shl 16) })) throw encryptedError(rel)
                }
            }

            val total = entries.filter { it.name.startsWith(prefix) }.map { maxOf(0L, it.size) }.sum()
            val free = destParent.usableSpace
            if (free in 1 until total + (256L shl 20)) {
                throw IpaException("not enough free space: need about ${total shr 20} MiB, have ${free shr 20} MiB")
            }

            val dest = File(destParent, appName)
            if (dest.exists()) dest.deleteRecursively()
            val contents = File(dest, "Contents")
            var done = 0L
            val buf = ByteArray(1 shl 20)
            for (e in entries) {
                if (cancelled()) { dest.deleteRecursively(); throw IpaException("cancelled") }
                if (!e.name.startsWith(prefix)) continue
                val rel = e.name.removePrefix(prefix)
                if (rel.startsWith(SKIP_PREFIX_1) || rel.startsWith(SKIP_PREFIX_2)) continue
                val target = when {
                    rel == "Info.plist" -> File(contents, "Info.plist")
                    rel == exe -> File(File(contents, "MacOS"), exe)
                    rel.startsWith("Frameworks/") -> File(File(contents, "MacOS"), rel)
                    else -> File(File(contents, "Resources"), rel)
                }
                val base = dest.canonicalFile
                if (!target.canonicalFile.path.startsWith(base.path + File.separator)) {
                    throw IpaException("unsafe path in the package: ${e.name}")
                }
                target.parentFile?.mkdirs()
                zip.getInputStream(e).use { input ->
                    target.outputStream().use { out ->
                        while (true) {
                            val n = input.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            done += n
                            progress(done, total)
                        }
                    }
                }
                if (rel == exe || (rel.startsWith("Frameworks/") && !rel.contains("."))) target.setExecutable(true, false)
            }
            File(File(contents, "MacOS"), exe).setExecutable(true, false)
            ensureXmlPlist(File(contents, "Info.plist"))
            return Result(dest, exe, bundleId, done)
        }
    }

    /** The runtime reads Info.plist as XML text; an iOS package ships it binary, so it is rewritten as XML (once). */
    fun ensureXmlPlist(file: File) {
        if (!file.isFile) return
        val bytes = file.readBytes()
        if (bytes.size < 6 || String(bytes, 0, 6, Charsets.US_ASCII) != "bplist") return
        val out = StringBuilder("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">\n")
        writeValue(out, Plist.parseDict(bytes))
        out.append("</plist>\n")
        file.writeText(out.toString())
    }

    private fun escape(s: String) = s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

    private fun writeValue(out: StringBuilder, v: Any?) {
        when (v) {
            is Map<*, *> -> {
                out.append("<dict>\n")
                for ((k, x) in v) {
                    if (x == null) continue
                    out.append("<key>").append(escape(k.toString())).append("</key>\n")
                    writeValue(out, x)
                }
                out.append("</dict>\n")
            }
            is List<*> -> {
                out.append("<array>\n")
                for (x in v) if (x != null) writeValue(out, x)
                out.append("</array>\n")
            }
            is Boolean -> out.append(if (v) "<true/>\n" else "<false/>\n")
            is Int, is Long -> out.append("<integer>").append(v.toString()).append("</integer>\n")
            is Float, is Double -> out.append("<real>").append(v.toString()).append("</real>\n")
            else -> out.append("<string>").append(escape(v.toString())).append("</string>\n")
        }
    }

    private fun encryptedError(what: String) = IpaException(
        "$what is still encrypted by the App Store (FairPlay). Machlator cannot run an encrypted package and does not " +
            "decrypt one; use a package whose binaries are not encrypted."
    )

    /** True when the arm64 Mach-O in [head] carries LC_ENCRYPTION_INFO(_64) with cryptid != 0. */
    internal fun encrypted(head: ByteArray): Boolean {
        fun u32le(o: Int) = (head[o].toLong() and 0xff) or ((head[o + 1].toLong() and 0xff) shl 8) or
            ((head[o + 2].toLong() and 0xff) shl 16) or ((head[o + 3].toLong() and 0xff) shl 24)
        fun u32be(o: Int) = (head[o + 3].toLong() and 0xff) or ((head[o + 2].toLong() and 0xff) shl 8) or
            ((head[o + 1].toLong() and 0xff) shl 16) or ((head[o].toLong() and 0xff) shl 24)
        if (head.size < 32) return false
        var base = 0
        if (u32be(0) == 0xcafebabeL) {  // fat: take the first arm64 slice (cputype 0x0100000c)
            val n = u32be(4).toInt()
            var found = false
            for (i in 0 until n) {
                val o = 8 + i * 20
                if (o + 20 > head.size) break
                if (u32be(o) == 0x0100000cL) { base = u32be(o + 8).toInt(); found = true; break }
            }
            if (!found || base + 32 > head.size) return false  // the slice lies beyond what was read
        }
        if (u32le(base) != 0xfeedfacfL) return false
        val ncmds = u32le(base + 16).toInt()
        var off = base + 32
        for (i in 0 until ncmds) {
            if (off + 8 > head.size) return false
            val cmd = u32le(off)
            val size = u32le(off + 4).toInt()
            if ((cmd == 0x2cL || cmd == 0x21L) && off + 20 <= head.size) return u32le(off + 16) != 0L
            if (size < 8) return false
            off += size
        }
        return false
    }
}
