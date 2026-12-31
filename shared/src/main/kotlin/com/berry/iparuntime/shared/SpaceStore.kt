package com.berry.iparuntime.shared

import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.UUID

data class VirtualSpace(
    val id: String,
    val name: String,
    val parentSpaceId: String?,
    val createdAtMillis: Long,
)

data class InstalledIpaRecord(
    val bundleId: String,
    val label: String,
    val executableName: String,
    val appDirName: String,
    val versionName: String,
    val minIosVersion: String,
    val isArm64e: Boolean,
    val dataUuid: String,
    val hasIcon: Boolean,
)

/**
 * 虚拟空间与 iOS 沙箱容器管理器（纯 Kotlin，无 Android 依赖）：
 * - 每个空间独立维护 `Bundle/Application/<bundleId>/<App>.app` 与 `Data/Application/<UUID>/{Documents,Library,tmp}`；
 * - 支持多开空间克隆与可选用户自备 iOS Runtime Base (`dyld_shared_cache`) 挂载。
 */
class SpaceStore(private val baseDir: File) {
    private val spacesDir = File(baseDir, "spaces").apply { mkdirs() }

    fun spaceDir(spaceId: String): File {
        require(spaceId.matches(Regex("[A-Za-z0-9._-]{1,48}"))) { "非法空间 ID: $spaceId" }
        return File(spacesDir, spaceId)
    }

    fun ensureDefaultSpace(): VirtualSpace {
        val dir = spaceDir("default")
        if (!File(dir, "space.meta").isFile) {
            createSpace("default", "Default Space", null)
        }
        return listSpaces().first { it.id == "default" }
    }

    fun createSpace(id: String, name: String, parentSpaceId: String? = null): VirtualSpace {
        val dir = spaceDir(id)
        File(dir, "root/var/mobile/Containers/Bundle/Application").mkdirs()
        File(dir, "root/var/mobile/Containers/Data/Application").mkdirs()
        File(dir, "root/System/Library/Frameworks").mkdirs()
        File(dir, "apps").mkdirs()
        File(dir, "run").mkdirs()

        val now = System.currentTimeMillis()
        val meta = buildString {
            append("id=").append(id).append('\n')
            append("name=").append(name.replace('\n', ' ')).append('\n')
            append("parent=").append(parentSpaceId ?: "").append('\n')
            append("created=").append(now).append('\n')
        }
        atomicWrite(File(dir, "space.meta"), meta.toByteArray())
        return VirtualSpace(id, name, parentSpaceId, now)
    }

    fun listSpaces(): List<VirtualSpace> {
        val list = spacesDir.listFiles()?.mapNotNull { d ->
            val mf = File(d, "space.meta")
            if (!mf.isFile) return@mapNotNull null
            val kv = mf.readLines().mapNotNull { line ->
                val i = line.indexOf('=')
                if (i <= 0) null else line.substring(0, i) to line.substring(i + 1)
            }.toMap()
            VirtualSpace(
                id = kv["id"] ?: d.name,
                name = kv["name"] ?: d.name,
                parentSpaceId = kv["parent"]?.takeIf { it.isNotEmpty() },
                createdAtMillis = kv["created"]?.toLongOrNull() ?: 0L,
            )
        }.orEmpty()
        return list.sortedBy { if (it.id == "default") 0L else it.createdAtMillis }
    }

    /** 安装并解包 `.ipa` 到指定空间的 iOS Bundle 容器，建立独立 `Data/Application/<UUID>` 目录并缓存桌面图标。 */
    fun installIpa(spaceId: String, ipaFile: File): InstalledIpaRecord {
        val meta = IpaParser.parse(ipaFile)
        if (meta.isEncrypted) {
            throw IOException("检测到 FairPlay 加密 (cryptid != 0)，请导入已脱壳的 ARM64 .ipa")
        }
        val dir = spaceDir(spaceId)
        val bundleRoot = File(dir, "root/var/mobile/Containers/Bundle/Application/${meta.bundleId}")
        bundleRoot.deleteRecursively()
        bundleRoot.mkdirs()

        ZipReader(ipaFile).use { zip ->
            for (entry in zip.entries) {
                if (!entry.name.startsWith("Payload/") || entry.name.endsWith("/")) continue
                val rel = entry.name.removePrefix("Payload/")
                val dst = File(bundleRoot, rel).canonicalFile
                if (!dst.path.startsWith(bundleRoot.canonicalPath + File.separator)) {
                    throw IOException("阻断路径越界: ${entry.name}")
                }
                dst.parentFile?.mkdirs()
                dst.outputStream().use { out -> zip.streamEntry(entry) { c, n -> out.write(c, 0, n) } }
                if (rel == "${meta.appDirName}/${meta.executableName}" || rel.endsWith(".dylib")) {
                    dst.setExecutable(true, false)
                }
            }
        }

        val appMetaDir = File(dir, "apps/${meta.bundleId}").apply { mkdirs() }
        val existingUuid = readAppKv(File(appMetaDir, "meta.kv"))["dataUuid"]
        val uuid = existingUuid ?: UUID.randomUUID().toString().uppercase()
        val dataRoot = File(dir, "root/var/mobile/Containers/Data/Application/$uuid")
        listOf("Documents", "Library/Caches", "Library/Preferences", "tmp").forEach { File(dataRoot, it).mkdirs() }

        var hasIcon = false
        if (meta.iconPngBytes != null && meta.iconPngBytes.isNotEmpty()) {
            atomicWrite(File(appMetaDir, "icon.png"), meta.iconPngBytes)
            hasIcon = true
        }

        val rec = InstalledIpaRecord(
            bundleId = meta.bundleId,
            label = meta.label,
            executableName = meta.executableName,
            appDirName = meta.appDirName,
            versionName = meta.versionName,
            minIosVersion = meta.minIosVersion,
            isArm64e = meta.isArm64e,
            dataUuid = uuid,
            hasIcon = hasIcon,
        )
        val kvText = buildString {
            append("bundleId=").append(rec.bundleId).append('\n')
            append("label=").append(rec.label.replace('\n', ' ')).append('\n')
            append("executableName=").append(rec.executableName).append('\n')
            append("appDirName=").append(rec.appDirName).append('\n')
            append("versionName=").append(rec.versionName).append('\n')
            append("minIosVersion=").append(rec.minIosVersion).append('\n')
            append("isArm64e=").append(rec.isArm64e).append('\n')
            append("dataUuid=").append(rec.dataUuid).append('\n')
            append("hasIcon=").append(rec.hasIcon).append('\n')
        }
        atomicWrite(File(appMetaDir, "meta.kv"), kvText.toByteArray())
        return rec
    }

    fun listInstalledApps(spaceId: String): List<InstalledIpaRecord> {
        val appsDir = File(spaceDir(spaceId), "apps")
        return appsDir.listFiles()?.mapNotNull { d ->
            val f = File(d, "meta.kv")
            if (!f.isFile) return@mapNotNull null
            val kv = readAppKv(f)
            val bid = kv["bundleId"] ?: return@mapNotNull null
            InstalledIpaRecord(
                bundleId = bid,
                label = kv["label"] ?: bid,
                executableName = kv["executableName"] ?: bid,
                appDirName = kv["appDirName"] ?: "$bid.app",
                versionName = kv["versionName"] ?: "1.0",
                minIosVersion = kv["minIosVersion"] ?: "14.0",
                isArm64e = kv["isArm64e"] == "true",
                dataUuid = kv["dataUuid"] ?: "",
                hasIcon = kv["hasIcon"] == "true",
            )
        }?.sortedBy { it.label.lowercase() }.orEmpty()
    }

    fun executableFile(spaceId: String, app: InstalledIpaRecord): File =
        File(spaceDir(spaceId), "root/var/mobile/Containers/Bundle/Application/${app.bundleId}/${app.appDirName}/${app.executableName}")

    fun clearAppData(spaceId: String, app: InstalledIpaRecord) {
        if (app.dataUuid.isBlank()) return
        val dataRoot = File(spaceDir(spaceId), "root/var/mobile/Containers/Data/Application/${app.dataUuid}")
        dataRoot.deleteRecursively()
        listOf("Documents", "Library/Caches", "Library/Preferences", "tmp").forEach { File(dataRoot, it).mkdirs() }
    }

    fun uninstallApp(spaceId: String, app: InstalledIpaRecord) {
        if (app.dataUuid.isNotBlank()) {
            File(spaceDir(spaceId), "root/var/mobile/Containers/Data/Application/${app.dataUuid}").deleteRecursively()
        }
        File(spaceDir(spaceId), "root/var/mobile/Containers/Bundle/Application/${app.bundleId}").deleteRecursively()
        File(spaceDir(spaceId), "apps/${app.bundleId}").deleteRecursively()
    }

    private fun readAppKv(file: File): Map<String, String> =
        if (!file.isFile) emptyMap() else file.readLines().mapNotNull { l ->
            val i = l.indexOf('=')
            if (i <= 0) null else l.substring(0, i) to l.substring(i + 1)
        }.toMap()

    private fun atomicWrite(dst: File, bytes: ByteArray) {
        dst.parentFile?.mkdirs()
        val tmp = File(dst.path + ".bir-tmp")
        tmp.writeBytes(bytes)
        Files.move(tmp.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
    }
}

/**
 * 可选的用户自备 iOS 系统底座校验与导入器：
 * 支持识别 `dyld_v1   arm64` / `dyld_v1  arm64e` 共享缓存与精简 iOS Frameworks ZIP。
 */
object IpswBaseImporter {
    data class DyldCacheHeader(val magic: String, val arch: String)

    fun inspectDyldSharedCacheHeader(bytes: ByteArray): DyldCacheHeader? {
        if (bytes.size < 16) return null
        var end = 0
        while (end < 16 && bytes[end].toInt() != 0) end++
        val magic = String(bytes, 0, end, Charsets.ISO_8859_1)
        if (!magic.startsWith("dyld_v1")) return null
        val arch = magic.removePrefix("dyld_v1").trim()
        return DyldCacheHeader(magic, arch)
    }

    fun importOptionalBaseZip(store: SpaceStore, spaceId: String, zipFile: File): Int {
        val root = File(store.spaceDir(spaceId), "root").apply { mkdirs() }
        var count = 0
        ZipReader(zipFile).use { zip ->
            for (e in zip.entries) {
                val rel = e.name.trimStart('/')
                if (rel.isEmpty() || rel.endsWith("/")) continue
                val dst = File(root, rel).canonicalFile
                if (!dst.path.startsWith(root.canonicalPath + File.separator)) {
                    throw IOException("非法底座路径: ${e.name}")
                }
                dst.parentFile?.mkdirs()
                dst.outputStream().use { out -> zip.streamEntry(e) { c, n -> out.write(c, 0, n) } }
                count++
            }
        }
        return count
    }
}
