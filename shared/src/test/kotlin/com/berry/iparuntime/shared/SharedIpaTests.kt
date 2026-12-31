package com.berry.iparuntime.shared

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.CRC32
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class SharedIpaTests {
    @get:Rule
    val tmp = TemporaryFolder()

    /** 构造合法的 64 位 ARM64 Mach-O 二进制（支持切换 FairPlay cryptid 与 arm64e subtype）。 */
    private fun buildSyntheticArm64MachO(encrypted: Boolean = false, arm64e: Boolean = false): ByteArray {
        val cmds = ByteArrayOutputStream()
        fun leInt(v: Int) = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(v).array()
        fun leLong(v: Long) = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(v).array()

        // 1. LC_SEGMENT_64 (__TEXT, 72 bytes)
        cmds.write(leInt(0x19)); cmds.write(leInt(72))
        val segName = ByteArray(16).apply { "__TEXT".toByteArray().copyInto(this) }
        cmds.write(segName); cmds.write(ByteArray(48))

        // 2. LC_LOAD_DYLIB (/System/Library/Frameworks/UIKit.framework/UIKit)
        val dylibStr = "/System/Library/Frameworks/UIKit.framework/UIKit\u0000".toByteArray()
        val dylibCmdSize = ((24 + dylibStr.size + 7) and 7.inv())
        cmds.write(leInt(0x0C)); cmds.write(leInt(dylibCmdSize))
        cmds.write(leInt(24)); cmds.write(ByteArray(12))
        cmds.write(dylibStr); cmds.write(ByteArray(dylibCmdSize - 24 - dylibStr.size))

        // 3. LC_MAIN (24 bytes, entryoff = 0x4000)
        cmds.write(leInt(0x80000028.toInt())); cmds.write(leInt(24))
        cmds.write(leLong(0x4000L)); cmds.write(leLong(0L))

        // 4. LC_ENCRYPTION_INFO_64 (24 bytes)
        cmds.write(leInt(0x2C)); cmds.write(leInt(24))
        cmds.write(leInt(0x4000)); cmds.write(leInt(0x4000)); cmds.write(leInt(if (encrypted) 1 else 0)); cmds.write(leInt(0))

        // 5. LC_BUILD_VERSION (24 bytes, iOS 16.4)
        cmds.write(leInt(0x32)); cmds.write(leInt(24))
        cmds.write(leInt(2 /* iOS */)); cmds.write(leInt((16 shl 16) or (4 shl 8))); cmds.write(leInt((17 shl 16))); cmds.write(leInt(0))

        val cmdBytes = cmds.toByteArray()
        val out = ByteArrayOutputStream()
        out.write(leInt(0xFEEDFACF.toInt()))
        out.write(leInt(0x0100000C)) // CPU_TYPE_ARM64
        out.write(leInt(if (arm64e) 2 else 0))
        out.write(leInt(2)) // MH_EXECUTE
        out.write(leInt(5)) // ncmds
        out.write(leInt(cmdBytes.size))
        out.write(leInt(0x200000)) // flags
        out.write(leInt(0)) // reserved
        out.write(cmdBytes)
        return out.toByteArray()
    }

    /** 构造最小合法的 Apple CgBI 1x1 像素 (BGRA 预乘 -> 标准 RGBA 还原测试) PNG。 */
    private fun buildSyntheticCgBiPng(r: Int, g: Int, b: Int, a: Int): ByteArray {
        fun chunk(type: String, data: ByteArray): ByteArray {
            val out = ByteArrayOutputStream()
            val tb = type.toByteArray(Charsets.ISO_8859_1)
            out.write(ByteBuffer.allocate(4).order(ByteOrder.BIG_ENDIAN).putInt(data.size).array())
            out.write(tb); out.write(data)
            val crc = CRC32().apply { update(tb); update(data) }.value.toInt()
            out.write(ByteBuffer.allocate(4).order(ByteOrder.BIG_ENDIAN).putInt(crc).array())
            return out.toByteArray()
        }
        val ihdr = ByteBuffer.allocate(13).order(ByteOrder.BIG_ENDIAN)
            .putInt(1).putInt(1).put(8).put(6).put(0).put(0).put(0).array()
        // CgBI 存储预乘 BGRA + 裸 deflate (nowrap=true)
        val rawScan = byteArrayOf(0, b.toByte(), g.toByte(), r.toByte(), a.toByte())
        val def = Deflater(Deflater.DEFAULT_COMPRESSION, true).apply { setInput(rawScan); finish() }
        val buf = ByteArray(128)
        val n = def.deflate(buf)
        def.end()

        val out = ByteArrayOutputStream()
        out.write(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A))
        out.write(chunk("CgBI", ByteArray(4)))
        out.write(chunk("IHDR", ihdr))
        out.write(chunk("IDAT", buf.copyOf(n)))
        out.write(chunk("IEND", ByteArray(0)))
        return out.toByteArray()
    }

    @Test
    fun parseBinaryPlist00AndXmlPlist() {
        // 最小合法 bplist00: dict { "CFBundleIdentifier" -> "com.berry.iosdemo", "OK" -> true }
        val bplist = ByteArrayOutputStream()
        bplist.write("bplist00".toByteArray())
        val off0 = bplist.size() // dict (2 entries): keys=[1,2], vals=[3,4]
        bplist.write(byteArrayOf(0xD2.toByte(), 1, 2, 3, 4))
        val off1 = bplist.size() // ASCII "CFBundleIdentifier" (18 bytes -> 0x5F 0x10 0x12)
        bplist.write(byteArrayOf(0x5F, 0x10, 18))
        bplist.write("CFBundleIdentifier".toByteArray())
        val off2 = bplist.size() // ASCII "OK"
        bplist.write(byteArrayOf(0x52)); bplist.write("OK".toByteArray())
        val off3 = bplist.size() // ASCII "com.berry.iosdemo" (17 bytes)
        bplist.write(byteArrayOf(0x5F, 0x10, 17))
        bplist.write("com.berry.iosdemo".toByteArray())
        val off4 = bplist.size() // true (0x09)
        bplist.write(byteArrayOf(0x09))

        val offTable = bplist.size()
        bplist.write(byteArrayOf(off0.toByte(), off1.toByte(), off2.toByte(), off3.toByte(), off4.toByte()))
        val trailer = ByteBuffer.allocate(32).order(ByteOrder.BIG_ENDIAN)
            .put(ByteArray(6)).put(1).put(1).putLong(5).putLong(0).putLong(offTable.toLong()).array()
        bplist.write(trailer)

        val d = PlistParser.parseDict(bplist.toByteArray())
        assertEquals("com.berry.iosdemo", d["CFBundleIdentifier"])
        assertEquals(true, d["OK"])

        val xml = """
            <?xml version="1.0" encoding="UTF-8"?>
            <plist version="1.0"><dict>
              <key>CFBundleIdentifier</key><string>com.berry.xml</string>
              <key>CFBundleVersion</key><integer>42</integer>
            </dict></plist>
        """.trimIndent().toByteArray()
        val xd = PlistParser.parseDict(xml)
        assertEquals("com.berry.xml", xd["CFBundleIdentifier"])
        assertEquals(42L, xd["CFBundleVersion"])
    }

    @Test
    fun convertAppleCgBiPngToStandardRgbaPng() {
        val cgbi = buildSyntheticCgBiPng(r = 109, g = 40, b = 217, a = 255)
        assertTrue(CgBiPngDecoder.isCgBiPng(cgbi))
        val std = CgBiPngDecoder.normalizeToStandardPng(cgbi)
        assertFalse("转换后绝不能保留 CgBI 私有头", CgBiPngDecoder.isCgBiPng(std))
        assertEquals("IHDR", String(std, 12, 4))
    }

    @Test
    fun inspectArm64MachOAndDetectFairPlayEncryption() {
        val dec = MachOParser.parse(buildSyntheticArm64MachO(encrypted = false, arm64e = true))
        assertFalse(dec.isEncrypted)
        assertTrue(dec.isArm64e)
        assertEquals(0x4000L, dec.entryOffset)
        assertEquals("16.4", dec.minIosVersion)
        assertTrue(dec.linkedDylibs.any { "UIKit" in it })

        val enc = MachOParser.parse(buildSyntheticArm64MachO(encrypted = true))
        assertTrue(enc.isEncrypted)
    }

    @Test
    fun parseAndInstallSyntheticIpaIntoVirtualSpaceAndCheckDyldCache() {
        val ipa = tmp.newFile("BerryDemo.ipa")
        val xmlPlist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <plist version="1.0"><dict>
              <key>CFBundleIdentifier</key><string>com.berry.demoios</string>
              <key>CFBundleDisplayName</key><string>Berry iOS</string>
              <key>CFBundleExecutable</key><string>BerryDemo</string>
              <key>CFBundleShortVersionString</key><string>1.2.3</string>
              <key>CFBundleIconFiles</key><array><string>AppIcon60x60</string></array>
            </dict></plist>
        """.trimIndent().toByteArray()

        ZipOutputStream(FileOutputStream(ipa)).use { z ->
            z.putNextEntry(ZipEntry("Payload/BerryDemo.app/Info.plist")); z.write(xmlPlist); z.closeEntry()
            z.putNextEntry(ZipEntry("Payload/BerryDemo.app/BerryDemo")); z.write(buildSyntheticArm64MachO()); z.closeEntry()
            z.putNextEntry(ZipEntry("Payload/BerryDemo.app/AppIcon60x60@3x.png"))
            z.write(buildSyntheticCgBiPng(109, 40, 217, 255)); z.closeEntry()
        }

        val store = SpaceStore(tmp.newFolder("bir-spaces"))
        store.ensureDefaultSpace()
        val rec = store.installIpa("default", ipa)
        assertEquals("com.berry.demoios", rec.bundleId)
        assertEquals("Berry iOS", rec.label)
        assertEquals("16.4", rec.minIosVersion)
        assertTrue(rec.hasIcon)
        assertTrue(store.executableFile("default", rec).isFile)
        assertEquals(1, store.listInstalledApps("default").size)

        val cacheHdr = IpswBaseImporter.inspectDyldSharedCacheHeader("dyld_v1  arm64e\u0000".toByteArray())
        assertNotNull(cacheHdr)
        assertEquals("arm64e", cacheHdr!!.arch)
    }
}
