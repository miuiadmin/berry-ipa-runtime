package com.berry.iparuntime.shared

import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import javax.xml.parsers.DocumentBuilderFactory
import org.w3c.dom.Element
import org.w3c.dom.Node

/**
 * 纯 Kotlin Apple Property List 解析器：
 * 同时支持真实 iOS `.ipa` 最常见的二进制 `bplist00` 格式与 XML Plist 格式，零第三方依赖。
 */
object PlistParser {
    fun parse(bytes: ByteArray): Any? {
        if (bytes.size >= 8 &&
            bytes[0] == 'b'.code.toByte() && bytes[1] == 'p'.code.toByte() &&
            bytes[2] == 'l'.code.toByte() && bytes[3] == 'i'.code.toByte() &&
            bytes[4] == 's'.code.toByte() && bytes[5] == 't'.code.toByte()
        ) {
            return parseBinary(bytes)
        }
        return parseXml(bytes)
    }

    @Suppress("UNCHECKED_CAST")
    fun parseDict(bytes: ByteArray): Map<String, Any?> =
        (parse(bytes) as? Map<String, Any?>) ?: throw IOException("Plist 根节点不是 Dictionary")

    /** 解析 Apple Binary Plist (`bplist00`)。 */
    private fun parseBinary(data: ByteArray): Any? {
        if (data.size < 40) throw IOException("bplist00 长度不足")
        val trailer = ByteBuffer.wrap(data, data.size - 32, 32).order(ByteOrder.BIG_ENDIAN)
        val offsetIntSize = trailer.get(6).toInt() and 0xff
        val objectRefSize = trailer.get(7).toInt() and 0xff
        val numObjects = trailer.getLong(8).toInt()
        val topObject = trailer.getLong(16).toInt()
        val offsetTableOffset = trailer.getLong(24).toInt()

        if (offsetIntSize !in 1..8 || objectRefSize !in 1..8 ||
            numObjects <= 0 || numObjects > 200_000 ||
            offsetTableOffset < 8 || offsetTableOffset + numObjects * offsetIntSize > data.size - 32
        ) {
            throw IOException("bplist00 trailer 字段非法")
        }

        fun readUIntBE(pos: Int, size: Int): Long {
            var v = 0L
            for (i in 0 until size) v = (v shl 8) or (data[pos + i].toLong() and 0xffL)
            return v
        }

        val offsets = IntArray(numObjects) { i ->
            readUIntBE(offsetTableOffset + i * offsetIntSize, offsetIntSize).toInt()
        }

        fun readLength(marker: Int, posAfterMarker: Int): Pair<Int, Int> {
            val low = marker and 0x0f
            if (low != 0x0f) return low to posAfterMarker
            val intMarker = data[posAfterMarker].toInt() and 0xff
            if ((intMarker ushr 4) != 0x1) throw IOException("bplist00 扩展长度标记非法")
            val intBytes = 1 shl (intMarker and 0x0f)
            val len = readUIntBE(posAfterMarker + 1, intBytes).toInt()
            return len to (posAfterMarker + 1 + intBytes)
        }

        fun readObj(idx: Int, depth: Int): Any? {
            if (depth > 64 || idx < 0 || idx >= numObjects) throw IOException("bplist00 对象引用越界或递归过深")
            val off = offsets[idx]
            if (off < 8 || off >= offsetTableOffset) throw IOException("bplist00 对象偏移越界")
            val marker = data[off].toInt() and 0xff
            val hi = marker ushr 4
            val lo = marker and 0x0f

            return when (hi) {
                0x0 -> when (lo) {
                    0x0 -> null
                    0x8 -> false
                    0x9 -> true
                    else -> null
                }
                0x1 -> { // int
                    val n = 1 shl lo
                    readUIntBE(off + 1, n)
                }
                0x2 -> { // real
                    val n = 1 shl lo
                    val bb = ByteBuffer.wrap(data, off + 1, n).order(ByteOrder.BIG_ENDIAN)
                    if (n == 4) bb.float.toDouble() else bb.double
                }
                0x3 -> ByteBuffer.wrap(data, off + 1, 8).order(ByteOrder.BIG_ENDIAN).double
                0x4 -> { // data
                    val (len, start) = readLength(marker, off + 1)
                    data.copyOfRange(start, start + len)
                }
                0x5 -> { // ASCII string
                    val (len, start) = readLength(marker, off + 1)
                    String(data, start, len, Charsets.ISO_8859_1)
                }
                0x6 -> { // UTF-16BE string
                    val (chars, start) = readLength(marker, off + 1)
                    String(data, start, chars * 2, Charsets.UTF_16BE)
                }
                0xA -> { // array
                    val (count, start) = readLength(marker, off + 1)
                    List(count) { i ->
                        val ref = readUIntBE(start + i * objectRefSize, objectRefSize).toInt()
                        readObj(ref, depth + 1)
                    }
                }
                0xD -> { // dict
                    val (count, start) = readLength(marker, off + 1)
                    val map = LinkedHashMap<String, Any?>(count)
                    val valStart = start + count * objectRefSize
                    for (i in 0 until count) {
                        val kRef = readUIntBE(start + i * objectRefSize, objectRefSize).toInt()
                        val vRef = readUIntBE(valStart + i * objectRefSize, objectRefSize).toInt()
                        val k = readObj(kRef, depth + 1)?.toString() ?: continue
                        map[k] = readObj(vRef, depth + 1)
                    }
                    map
                }
                else -> null
            }
        }

        return readObj(topObject, 0)
    }

    /** 解析 XML Plist（关闭外部实体防 XXE）。 */
    private fun parseXml(data: ByteArray): Any? {
        val dbf = DocumentBuilderFactory.newInstance().apply {
            runCatching { setFeature("http://apache.org/xml/features/disallow-doctype-decl", false) }
            runCatching { setFeature("http://xml.org/sax/features/external-general-entities", false) }
            runCatching { setFeature("http://xml.org/sax/features/external-parameter-entities", false) }
            runCatching { setFeature("http://apache.org/xml/features/nonvalidating/load-external-dtd", false) }
        }
        val doc = dbf.newDocumentBuilder().parse(data.inputStream())
        val root = doc.documentElement
        val firstChild = childElements(root).firstOrNull() ?: return emptyMap<String, Any?>()
        return parseXmlNode(firstChild)
    }

    private fun parseXmlNode(el: Element): Any? = when (el.tagName) {
        "dict" -> {
            val children = childElements(el)
            val map = LinkedHashMap<String, Any?>()
            var i = 0
            while (i + 1 < children.size) {
                if (children[i].tagName == "key") {
                    map[children[i].textContent.trim()] = parseXmlNode(children[i + 1])
                    i += 2
                } else {
                    i++
                }
            }
            map
        }
        "array" -> childElements(el).map { parseXmlNode(it) }
        "string", "date" -> el.textContent
        "integer" -> el.textContent.trim().toLongOrNull() ?: 0L
        "real" -> el.textContent.trim().toDoubleOrNull() ?: 0.0
        "true" -> true
        "false" -> false
        "data" -> el.textContent.replace(Regex("\\s+"), "")
        else -> el.textContent
    }

    private fun childElements(node: Node): List<Element> {
        val out = ArrayList<Element>()
        var c = node.firstChild
        while (c != null) {
            if (c is Element) out += c
            c = c.nextSibling
        }
        return out
    }
}
