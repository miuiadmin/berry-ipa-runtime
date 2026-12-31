package com.berry.iparuntime.shared

import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder

data class MachOInfo(
    val sliceOffset: Long,
    val sliceSize: Long,
    val isArm64e: Boolean,
    val isEncrypted: Boolean,
    val entryOffset: Long,
    val minIosVersion: String?,
    val linkedDylibs: List<String>,
    val segmentNames: List<String>,
    val hasChainedFixups: Boolean,
)

/**
 * 纯 Kotlin Mach-O 64-bit (`0xFEEDFACF`) 与 Fat Universal Binary (`0xCAFEBABE`) 解析器：
 * - 自动定位 ARM64 / ARM64e 切片；
 * - 精准识别 `LC_ENCRYPTION_INFO_64`（`cryptid != 0` 即 FairPlay 加密未脱壳）；
 * - 解析 `LC_MAIN`、`LC_SEGMENT_64`、`LC_LOAD_DYLIB`、`LC_BUILD_VERSION` 与 `LC_DYLD_CHAINED_FIXUPS`。
 */
object MachOParser {
    private const val MH_MAGIC_64 = 0xFEEDFACF.toInt()
    private const val FAT_MAGIC = 0xCAFEBABE.toInt()
    private const val CPU_TYPE_ARM64 = 0x0100000C
    private const val CPU_SUBTYPE_ARM64E = 2

    private const val LC_SEGMENT_64 = 0x19
    private const val LC_LOAD_DYLIB = 0x0C
    private const val LC_LOAD_WEAK_DYLIB = 0x80000018.toInt()
    private const val LC_ENCRYPTION_INFO_64 = 0x2C
    private const val LC_MAIN = 0x80000028.toInt()
    private const val LC_BUILD_VERSION = 0x32
    private const val LC_DYLD_CHAINED_FIXUPS = 0x80000034.toInt()

    fun parse(bytes: ByteArray): MachOInfo {
        if (bytes.size < 32) throw IOException("Mach-O 文件过短")
        val be = ByteBuffer.wrap(bytes).order(ByteOrder.BIG_ENDIAN)
        val le = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)

        var sliceOff = 0L
        var sliceSize = bytes.size.toLong()

        if (be.getInt(0) == FAT_MAGIC) {
            val nfat = be.getInt(4)
            if (nfat <= 0 || nfat > 16 || 8 + nfat * 20 > bytes.size) throw IOException("Fat Mach-O 头损坏")
            var found = false
            for (i in 0 until nfat) {
                val base = 8 + i * 20
                val cputype = be.getInt(base)
                if (cputype == CPU_TYPE_ARM64) {
                    sliceOff = be.getInt(base + 8).toLong() and 0xffffffffL
                    sliceSize = be.getInt(base + 12).toLong() and 0xffffffffL
                    found = true
                    break
                }
            }
            if (!found) throw IOException("Fat Binary 中未找到 ARM64 切片")
        }

        val off = sliceOff.toInt()
        if (off + 32 > bytes.size || le.getInt(off) != MH_MAGIC_64) {
            throw IOException("不是有效的 64 位 ARM64 Mach-O 二进制")
        }
        val cputype = le.getInt(off + 4)
        if (cputype != CPU_TYPE_ARM64) throw IOException("不支持的 Mach-O CPU 类型: 0x${cputype.toString(16)}")
        val cpusubtype = le.getInt(off + 8) and 0x00ffffff
        val ncmds = le.getInt(off + 16)
        val sizeofcmds = le.getInt(off + 20)
        if (off + 32 + sizeofcmds > bytes.size) throw IOException("Mach-O Load Commands 越界")

        var encrypted = false
        var entryOff = -1L
        var minIos: String? = null
        var hasChained = false
        val dylibs = ArrayList<String>()
        val segs = ArrayList<String>()

        var p = off + 32
        repeat(ncmds) {
            if (p + 8 > bytes.size) return@repeat
            val cmd = le.getInt(p)
            val cmdSize = le.getInt(p + 4)
            if (cmdSize < 8 || p + cmdSize > bytes.size) return@repeat

            when (cmd) {
                LC_SEGMENT_64 -> if (cmdSize >= 24) {
                    var end = p + 8
                    while (end < p + 24 && bytes[end].toInt() != 0) end++
                    segs += String(bytes, p + 8, end - (p + 8), Charsets.ISO_8859_1)
                }
                LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB -> if (cmdSize >= 24) {
                    val strOff = le.getInt(p + 8)
                    if (strOff in 12 until cmdSize) {
                        var end = p + strOff
                        while (end < p + cmdSize && bytes[end].toInt() != 0) end++
                        dylibs += String(bytes, p + strOff, end - (p + strOff), Charsets.UTF_8)
                    }
                }
                LC_ENCRYPTION_INFO_64 -> if (cmdSize >= 20) {
                    val cryptId = le.getInt(p + 16)
                    if (cryptId != 0) encrypted = true
                }
                LC_MAIN -> if (cmdSize >= 16) {
                    entryOff = le.getLong(p + 8)
                }
                LC_BUILD_VERSION -> if (cmdSize >= 16) {
                    val minos = le.getInt(p + 12)
                    val maj = (minos ushr 16) and 0xffff
                    val min = (minos ushr 8) and 0xff
                    val pat = minos and 0xff
                    minIos = if (pat == 0) "$maj.$min" else "$maj.$min.$pat"
                }
                LC_DYLD_CHAINED_FIXUPS -> hasChained = true
            }
            p += cmdSize
        }

        return MachOInfo(
            sliceOffset = sliceOff,
            sliceSize = sliceSize,
            isArm64e = cpusubtype == CPU_SUBTYPE_ARM64E,
            isEncrypted = encrypted,
            entryOffset = entryOff,
            minIosVersion = minIos,
            linkedDylibs = dylibs,
            segmentNames = segs,
            hasChainedFixups = hasChained,
        )
    }
}
