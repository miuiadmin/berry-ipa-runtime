package com.berry.iparuntime.shared

import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.CRC32
import java.util.zip.Deflater
import java.util.zip.Inflater

/**
 * 纯 Kotlin Apple `CgBI` 非标准 PNG 转标准 RGBA PNG 转换器：
 * 真实 iPhone `.ipa` 内的应用图标常由 Xcode `pngcrush -iphone` 编码为 `CgBI` 格式：
 *   1) 多一个非标准 `CgBI` 块；
 *   2) `IDAT` 使用无 zlib 头的裸 Deflate 流；
 *   3) 像素为预乘 BGRA 而非标准非预乘 RGBA。
 * 本解码器直接还原为标准 PNG，确保 Android `BitmapFactory` 100% 正常显示真实 iOS 应用图标。
 */
object CgBiPngDecoder {
    private val PNG_SIG = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A)

    fun isCgBiPng(bytes: ByteArray): Boolean {
        if (bytes.size < 20) return false
        for (i in PNG_SIG.indices) if (bytes[i] != PNG_SIG[i]) return false
        return bytes[12] == 'C'.code.toByte() && bytes[13] == 'g'.code.toByte() &&
            bytes[14] == 'B'.code.toByte() && bytes[15] == 'I'.code.toByte()
    }

    /** 若输入为 Apple CgBI PNG 则转为标准 RGBA PNG；若是标准 PNG 则原样返回。 */
    fun normalizeToStandardPng(bytes: ByteArray): ByteArray {
        if (!isCgBiPng(bytes)) return bytes
        val bb = ByteBuffer.wrap(bytes).order(ByteOrder.BIG_ENDIAN)
        var p = 8
        var width = 0
        var height = 0
        var bitDepth = 8
        var colorType = 6
        val idatRaw = ByteArrayOutputStream()
        val otherChunks = ArrayList<Pair<String, ByteArray>>()

        while (p + 12 <= bytes.size) {
            val len = bb.getInt(p)
            val type = String(bytes, p + 4, 4, Charsets.ISO_8859_1)
            val dataStart = p + 8
            if (len < 0 || dataStart + len + 4 > bytes.size) break
            val payload = bytes.copyOfRange(dataStart, dataStart + len)
            p = dataStart + len + 4

            when (type) {
                "CgBI" -> Unit // 剥离 Apple 私有块
                "IHDR" -> {
                    val ih = ByteBuffer.wrap(payload).order(ByteOrder.BIG_ENDIAN)
                    width = ih.getInt(0)
                    height = ih.getInt(4)
                    bitDepth = payload[8].toInt() and 0xff
                    colorType = payload[9].toInt() and 0xff
                    otherChunks += type to payload
                }
                "IDAT" -> idatRaw.write(payload)
                "IEND" -> break
                else -> otherChunks += type to payload
            }
        }
        if (width <= 0 || height <= 0 || bitDepth != 8 || (colorType != 6 && colorType != 2)) {
            return bytes
        }

        // 1. 以裸 Deflate (nowrap=true) 解压 CgBI IDAT
        val bpp = if (colorType == 6) 4 else 3
        val stride = width * bpp
        val rawScanlines = inflateRaw(idatRaw.toByteArray(), height * (stride + 1))

        // 2. 反滤波 -> 反预乘 + BGRA->RGBA -> 以 Filter=0 重新拼装标准扫描线
        val prev = ByteArray(stride)
        val cur = ByteArray(stride)
        val rebuilt = ByteArray(height * (stride + 1))
        for (y in 0 until height) {
            val inRow = y * (stride + 1)
            if (inRow + stride >= rawScanlines.size) break
            val filter = rawScanlines[inRow].toInt() and 0xff
            for (x in 0 until stride) {
                val raw = rawScanlines[inRow + 1 + x].toInt() and 0xff
                val a = if (x >= bpp) (cur[x - bpp].toInt() and 0xff) else 0
                val b = prev[x].toInt() and 0xff
                val c = if (x >= bpp) (prev[x - bpp].toInt() and 0xff) else 0
                val recon = when (filter) {
                    0 -> raw
                    1 -> (raw + a) and 0xff
                    2 -> (raw + b) and 0xff
                    3 -> (raw + ((a + b) ushr 1)) and 0xff
                    4 -> (raw + paeth(a, b, c)) and 0xff
                    else -> raw
                }
                cur[x] = recon.toByte()
            }
            System.arraycopy(cur, 0, prev, 0, stride)

            val outRow = y * (stride + 1)
            rebuilt[outRow] = 0 // Filter=None
            var px = 0
            while (px < stride) {
                val bVal = cur[px].toInt() and 0xff
                val gVal = cur[px + 1].toInt() and 0xff
                val rVal = cur[px + 2].toInt() and 0xff
                if (bpp == 4) {
                    val aVal = cur[px + 3].toInt() and 0xff
                    if (aVal in 1..254) {
                        rebuilt[outRow + 1 + px] = ((rVal * 255) / aVal).coerceIn(0, 255).toByte()
                        rebuilt[outRow + 2 + px] = ((gVal * 255) / aVal).coerceIn(0, 255).toByte()
                        rebuilt[outRow + 3 + px] = ((bVal * 255) / aVal).coerceIn(0, 255).toByte()
                    } else {
                        rebuilt[outRow + 1 + px] = rVal.toByte()
                        rebuilt[outRow + 2 + px] = gVal.toByte()
                        rebuilt[outRow + 3 + px] = bVal.toByte()
                    }
                    rebuilt[outRow + 4 + px] = aVal.toByte()
                } else {
                    rebuilt[outRow + 1 + px] = rVal.toByte()
                    rebuilt[outRow + 2 + px] = gVal.toByte()
                    rebuilt[outRow + 3 + px] = bVal.toByte()
                }
                px += bpp
            }
        }

        // 3. 标准 zlib 压缩并重装合法 PNG
        val stdIdat = deflateZlib(rebuilt)
        val out = ByteArrayOutputStream()
        out.write(PNG_SIG)
        for ((type, payload) in otherChunks) writeChunk(out, type, payload)
        writeChunk(out, "IDAT", stdIdat)
        writeChunk(out, "IEND", ByteArray(0))
        return out.toByteArray()
    }

    private fun paeth(a: Int, b: Int, c: Int): Int {
        val p = a + b - c
        val pa = kotlin.math.abs(p - a)
        val pb = kotlin.math.abs(p - b)
        val pc = kotlin.math.abs(p - c)
        return when {
            pa <= pb && pa <= pc -> a
            pb <= pc -> b
            else -> c
        }
    }

    private fun inflateRaw(src: ByteArray, expected: Int): ByteArray {
        val inf = Inflater(true)
        return try {
            inf.setInput(src)
            val out = ByteArrayOutputStream(expected.coerceAtLeast(256))
            val buf = ByteArray(16384)
            while (!inf.finished()) {
                val n = inf.inflate(buf)
                if (n > 0) out.write(buf, 0, n) else break
            }
            out.toByteArray()
        } finally {
            inf.end()
        }
    }

    private fun deflateZlib(src: ByteArray): ByteArray {
        val def = Deflater()
        return try {
            def.setInput(src)
            def.finish()
            val out = ByteArrayOutputStream(src.size / 2 + 64)
            val buf = ByteArray(16384)
            while (!def.finished()) {
                val n = def.deflate(buf)
                if (n > 0) out.write(buf, 0, n) else break
            }
            out.toByteArray()
        } finally {
            def.end()
        }
    }

    private fun writeChunk(out: ByteArrayOutputStream, type: String, payload: ByteArray) {
        val tb = type.toByteArray(Charsets.ISO_8859_1)
        val hdr = ByteBuffer.allocate(4).order(ByteOrder.BIG_ENDIAN).putInt(payload.size).array()
        out.write(hdr)
        out.write(tb)
        out.write(payload)
        val crc = CRC32().apply { update(tb); update(payload) }.value.toInt()
        out.write(ByteBuffer.allocate(4).order(ByteOrder.BIG_ENDIAN).putInt(crc).array())
    }
}
