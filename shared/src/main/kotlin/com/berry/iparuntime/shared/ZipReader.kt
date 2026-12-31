package com.berry.iparuntime.shared

import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.EOFException
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.DataFormatException
import java.util.zip.Inflater

/**
 * 面向不可信 `.ipa` / `.ipsw` 归档的安全只读 ZIP 解析器，阻断 Zip Slip 路径穿越与异常膨胀。
 */
class ZipReader(file: File) : Closeable {
    class Entry(
        val name: String,
        val dataOffset: Long,
        val compressedSize: Long,
        val uncompressedSize: Long,
        val method: Int,
        val crc32: Int,
    )

    private val raf = RandomAccessFile(file, "r")
    val entries: List<Entry>
    val fileLength: Long = raf.length()

    init {
        try {
            if (fileLength < 22) throw IOException("不是有效的 ZIP/IPA 文件")
            val tailLen = minOf(fileLength, 65557L).toInt()
            val tail = le(readBytes(fileLength - tailLen, tailLen))
            val eocdPos = (tailLen - 22 downTo 0).firstOrNull {
                tail.getInt(it) == SIG_EOCD &&
                    (tail.getShort(it + 20).toInt() and 0xffff) == tailLen - 22 - it
            } ?: throw IOException("未找到 ZIP EOCD，不是有效的 IPA/IPSW 归档")

            val entryCount = tail.getShort(eocdPos + 10).toInt() and 0xffff
            val cdSize = tail.getInt(eocdPos + 12).toLong() and 0xffffffffL
            val cdOff = tail.getInt(eocdPos + 16).toLong() and 0xffffffffL
            val eocdFilePos = fileLength - tailLen + eocdPos
            if (entryCount == 0xffff || entryCount > MAX_ENTRIES || cdSize > MAX_CD_SIZE || cdOff + cdSize != eocdFilePos) {
                throw IOException("ZIP Central Directory 损坏或超限")
            }

            val cdBytes = readBytes(cdOff, cdSize.toInt())
            val cd = le(cdBytes)
            val list = ArrayList<Entry>(entryCount)
            var p = 0
            repeat(entryCount) {
                if (p + 46 > cdSize || cd.getInt(p) != SIG_CD) throw IOException("ZIP CD 条目损坏")
                fun u16(off: Int) = cd.getShort(p + off).toInt() and 0xffff
                if (u16(8) and 1 != 0) throw IOException("不支持加密 ZIP 条目")
                val method = u16(10)
                val crc = cd.getInt(p + 16)
                val comp = cd.getInt(p + 20).toLong() and 0xffffffffL
                val uncomp = cd.getInt(p + 24).toLong() and 0xffffffffL
                val nameLen = u16(28)
                val extraLen = u16(30)
                val commentLen = u16(32)
                val localOff = cd.getInt(p + 42).toLong() and 0xffffffffL
                val next = p + 46 + nameLen + extraLen + commentLen
                if (next > cdSize || localOff + 30 > cdOff) throw IOException("ZIP 条目越界")

                val name = String(cdBytes, p + 46, nameLen, Charsets.UTF_8)
                validateSafePath(name)

                val lh = le(readBytes(localOff, 30))
                if (lh.getInt(0) != SIG_LOCAL) throw IOException("ZIP Local Header 损坏")
                val dataOff = localOff + 30 + (lh.getShort(26).toInt() and 0xffff) + (lh.getShort(28).toInt() and 0xffff)
                if (dataOff + comp > cdOff) throw IOException("ZIP 数据区越界")

                list += Entry(name, dataOff, comp, uncomp, method, crc)
                p = next
            }
            entries = list
        } catch (t: Throwable) {
            raf.close()
            throw t
        }
    }

    fun find(name: String): Entry? = entries.firstOrNull { it.name == name }

    fun readBytes(offset: Long, length: Int): ByteArray {
        if (offset < 0 || length < 0 || offset + length > fileLength) throw IOException("读取越界")
        val buf = ByteArray(length)
        raf.seek(offset)
        raf.readFully(buf)
        return buf
    }

    fun readEntryBytes(entry: Entry, maxBytes: Int = 32 shl 20): ByteArray {
        if (entry.uncompressedSize > maxBytes) throw IOException("条目 ${entry.name} 体积超限")
        val out = ByteArrayOutputStream(entry.uncompressedSize.toInt().coerceAtLeast(0))
        var total = 0L
        streamEntry(entry) { chunk, n ->
            total += n
            if (total > maxBytes) throw IOException("条目 ${entry.name} 实际解压超限")
            out.write(chunk, 0, n)
        }
        return out.toByteArray()
    }

    fun streamEntry(entry: Entry, sink: (ByteArray, Int) -> Unit) {
        val inBuf = ByteArray(65536)
        var left = entry.compressedSize
        raf.seek(entry.dataOffset)
        val inflater = when (entry.method) {
            METHOD_STORED -> null
            METHOD_DEFLATED -> Inflater(true)
            else -> throw IOException("不支持的压缩方法: ${entry.method}")
        }
        val outBuf = if (inflater != null) ByteArray(65536) else null
        try {
            while (left > 0) {
                val n = minOf(inBuf.size.toLong(), left).toInt()
                val read = raf.read(inBuf, 0, n)
                if (read <= 0) throw EOFException("条目截断: ${entry.name}")
                left -= read
                if (inflater == null) {
                    sink(inBuf, read)
                } else {
                    inflater.setInput(inBuf, 0, read)
                    while (true) {
                        val k = inflater.inflate(outBuf!!)
                        if (k > 0) sink(outBuf, k) else break
                    }
                }
            }
        } catch (e: DataFormatException) {
            throw IOException("Deflate 数据损坏: ${entry.name}", e)
        } finally {
            inflater?.end()
        }
    }

    override fun close() = raf.close()

    companion object {
        const val METHOD_STORED = 0
        const val METHOD_DEFLATED = 8
        private const val SIG_EOCD = 0x06054b50
        private const val SIG_CD = 0x02014b50
        private const val SIG_LOCAL = 0x04034b50
        private const val MAX_ENTRIES = 65000
        private const val MAX_CD_SIZE = 64L shl 20

        fun validateSafePath(path: String) {
            if (path.isEmpty() || '\u0000' in path || '\\' in path || path.startsWith('/')) {
                throw IOException("非法归档路径: $path")
            }
            for (seg in path.split('/')) {
                if (seg == "..") throw IOException("阻断 Zip Slip 路径穿越: $path")
            }
        }

        private fun le(b: ByteArray): ByteBuffer = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)
    }
}
