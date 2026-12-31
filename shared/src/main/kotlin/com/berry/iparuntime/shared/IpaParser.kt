package com.berry.iparuntime.shared

import java.io.File
import java.io.IOException

data class IpaMetadata(
    val bundleId: String,
    val label: String,
    val executableName: String,
    val appDirName: String,
    val versionName: String,
    val buildNumber: String,
    val minIosVersion: String,
    val isEncrypted: Boolean,
    val isArm64e: Boolean,
    val linkedFrameworks: List<String>,
    val iconPngBytes: ByteArray?,
)

/**
 * 端到端 `.ipa` 解析器：
 * 定位 `Payload/<App>.app/Info.plist` -> 解析二进制/XML Plist -> 自动提取最高清应用图标并把 Apple CgBI 转为标准 RGBA PNG ->
 * 解析主 ARM64 Mach-O 可执行文件以检验 FairPlay 加密状态与依赖框架。
 */
object IpaParser {
    fun parse(ipaFile: File): IpaMetadata = ZipReader(ipaFile).use { zip ->
        val plistEntry = zip.entries.firstOrNull { e ->
            val parts = e.name.split('/')
            parts.size == 3 && parts[0] == "Payload" && parts[1].endsWith(".app") && parts[2] == "Info.plist"
        } ?: throw IOException("IPA 中未找到 Payload/*.app/Info.plist")

        val appPrefix = plistEntry.name.removeSuffix("Info.plist")
        val appDirName = appPrefix.removePrefix("Payload/").trimEnd('/')
        val plist = PlistParser.parseDict(zip.readEntryBytes(plistEntry))

        val bundleId = (plist["CFBundleIdentifier"] as? String)?.takeIf { it.isNotBlank() }
            ?: throw IOException("Info.plist 缺少 CFBundleIdentifier")
        val label = (plist["CFBundleDisplayName"] as? String)?.takeIf { it.isNotBlank() }
            ?: (plist["CFBundleName"] as? String)?.takeIf { it.isNotBlank() }
            ?: appDirName.removeSuffix(".app")
        val executable = (plist["CFBundleExecutable"] as? String)?.takeIf { it.isNotBlank() }
            ?: appDirName.removeSuffix(".app")
        val versionName = (plist["CFBundleShortVersionString"] as? String) ?: "1.0"
        val buildNumber = plist["CFBundleVersion"]?.toString() ?: "1"
        val minIosPlist = (plist["MinimumOSVersion"] as? String) ?: "14.0"

        // 提取并校验主 ARM64 Mach-O 可执行文件
        val execEntry = zip.find("$appPrefix$executable")
            ?: throw IOException("IPA 中未找到主可执行文件: $appPrefix$executable")
        val execBytes = zip.readEntryBytes(execEntry, maxBytes = 128 shl 20)
        val macho = MachOParser.parse(execBytes)

        // 解析应用图标候选列表并优先选择 @3x/@2x 最高清 PNG，同步完成 Apple CgBI -> RGBA 标准化
        val iconBytes = extractBestIcon(zip, appPrefix, plist)

        IpaMetadata(
            bundleId = bundleId,
            label = label,
            executableName = executable,
            appDirName = appDirName,
            versionName = versionName,
            buildNumber = buildNumber,
            minIosVersion = macho.minIosVersion ?: minIosPlist,
            isEncrypted = macho.isEncrypted,
            isArm64e = macho.isArm64e,
            linkedFrameworks = macho.linkedDylibs,
            iconPngBytes = iconBytes,
        )
    }

    @Suppress("UNCHECKED_CAST")
    private fun extractBestIcon(zip: ZipReader, appPrefix: String, plist: Map<String, Any?>): ByteArray? {
        val candidates = LinkedHashSet<String>()
        val iconsDict = plist["CFBundleIcons"] as? Map<String, Any?>
        val primary = iconsDict?.get("CFBundlePrimaryIcon") as? Map<String, Any?>
        (primary?.get("CFBundleIconFiles") as? List<*>)?.forEach { if (it is String) candidates += it }
        (primary?.get("CFBundleIconName") as? String)?.let { candidates += it }
        (plist["CFBundleIconFiles"] as? List<*>)?.forEach { if (it is String) candidates += it }
        (plist["CFBundleIconFile"] as? String)?.let { candidates += it }
        candidates += "AppIcon60x60"
        candidates += "AppIcon"

        val matched = zip.entries.filter { e ->
            e.name.startsWith(appPrefix) &&
                e.name.endsWith(".png", ignoreCase = true) &&
                '/' !in e.name.removePrefix(appPrefix) &&
                candidates.any { base -> e.name.removePrefix(appPrefix).startsWith(base, ignoreCase = true) }
        }.maxByOrNull { e ->
            val n = e.name.lowercase()
            val scaleScore = when {
                "@3x" in n -> 300_000L
                "@2x" in n -> 200_000L
                else -> 100_000L
            }
            scaleScore + e.uncompressedSize
        } ?: return null

        val raw = zip.readEntryBytes(matched, maxBytes = 8 shl 20)
        return CgBiPngDecoder.normalizeToStandardPng(raw)
    }
}
