package com.berry.iparuntime

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.provider.Settings
import androidx.core.content.FileProvider
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URI

/**
 * 应用内更新检查器：查询 GitHub Releases 最新版本、下载 APK 并调起系统安装器。
 * 纯宿主壳逻辑（网络 / 安装编排），不涉及任何 iOS 运行时逻辑。
 */
data class UpdateInfo(
    val version: String,
    val tag: String,
    val notes: String,
    val apkUrl: String,
    val htmlUrl: String,
    val sizeBytes: Long,
)

object UpdateChecker {
    const val REPO = "miuiadmin/berry-ipa-runtime"
    private const val API_URL = "https://api.github.com/repos/$REPO/releases/latest"
    private const val USER_AGENT = "BerryIpaRuntime"
    private const val ACCEPT = "application/vnd.github+json"
    private const val TIMEOUT_MS = 10_000

    private const val PREFS = "berry_update_prefs"
    private const val KEY_AUTO_CHECK = "auto_check"

    /** 读取当前安装包版本名，失败回落 "0.0.0"。 */
    fun currentVersion(context: Context): String = runCatching {
        val pm = context.packageManager
        val pkgInfo = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            pm.getPackageInfo(context.packageName, PackageManager.PackageInfoFlags.of(0))
        } else {
            @Suppress("DEPRECATION")
            pm.getPackageInfo(context.packageName, 0)
        }
        pkgInfo.versionName?.takeIf { it.isNotBlank() } ?: "0.0.0"
    }.getOrDefault("0.0.0")

    /** SemVer 2.0.0 优先级比较：major/minor/patch 数值比较；稳定版高于预发布；beta.N 中 N 按数值比较。 */
    fun isNewer(latest: String, current: String): Boolean =
        compareSemVer(parseSemVer(latest), parseSemVer(current)) > 0

    /** 查询最新 Release（不比较本机版本，始终返回解析结果）。 */
    fun checkLatestBlocking(): Result<UpdateInfo?> = runCatching { fetchLatestRelease() }

    /** 查询最新 Release 并与已安装版本比较：有新版本返回 info，已是最新返回 null，网络/解析异常返回 failure。 */
    fun checkLatestBlocking(context: Context): Result<UpdateInfo?> = runCatching {
        val info = fetchLatestRelease()
        if (isNewer(info.version, currentVersion(context))) info else null
    }

    fun isAutoCheckEnabled(context: Context): Boolean =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getBoolean(KEY_AUTO_CHECK, true)

    fun setAutoCheckEnabled(context: Context, enabled: Boolean) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(KEY_AUTO_CHECK, enabled)
            .apply()
    }

    /**
     * 流式下载 APK 到 destFile（先写 .part 再原子改名），进度回调 0..100。
     * 任何网络 / IO 异常均返回 false，并清理临时文件。
     */
    fun downloadApkBlocking(url: String, destFile: File, onProgress: (Int) -> Unit): Boolean {
        if (url.isBlank()) return false
        val partFile = File(destFile.parentFile, destFile.name + ".part")
        try {
            destFile.parentFile?.mkdirs()
            if (partFile.exists()) partFile.delete()
            val conn = openConnection(url)
            try {
                val code = conn.responseCode
                if (code !in 200..299) return false
                val total = conn.contentLengthLong
                var downloaded = 0L
                onProgress(0)
                conn.inputStream.use { input ->
                    FileOutputStream(partFile).use { output ->
                        val buffer = ByteArray(64 * 1024)
                        while (true) {
                            val read = input.read(buffer)
                            if (read < 0) break
                            output.write(buffer, 0, read)
                            downloaded += read
                            if (total > 0L) {
                                val pct = ((downloaded * 100L) / total).toInt().coerceIn(0, 100)
                                onProgress(pct)
                            }
                        }
                        output.flush()
                    }
                }
            } finally {
                runCatching { conn.disconnect() }
            }
            if (partFile.length() <= 0L) {
                partFile.delete()
                return false
            }
            if (destFile.exists()) destFile.delete()
            if (!partFile.renameTo(destFile)) {
                partFile.copyTo(destFile, overwrite = true)
                partFile.delete()
            }
            if (!destFile.isFile || destFile.length() <= 0L) return false
            onProgress(100)
            return true
        } catch (_: Throwable) {
            runCatching { partFile.delete() }
            return false
        }
    }

    /** 是否已获得「安装未知来源应用」权限。 */
    fun canInstallUnknownApps(context: Context): Boolean = runCatching {
        context.packageManager.canRequestPackageInstalls()
    }.getOrDefault(false)

    /** 打开本应用的「安装未知应用」系统授权页。 */
    fun openInstallPermissionSettings(activity: Activity) {
        runCatching {
            val intent = Intent(
                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:" + activity.packageName),
            )
            activity.startActivity(intent)
        }
    }

    /** 通过 FileProvider 调起系统包安装器。 */
    fun installApk(context: Context, apkFile: File) {
        runCatching {
            val uri = FileProvider.getUriForFile(
                context,
                context.packageName + ".fileprovider",
                apkFile,
            )
            val intent = Intent(Intent.ACTION_VIEW).apply {
                setDataAndType(uri, "application/vnd.android.package-archive")
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
            }
            context.startActivity(intent)
        }
    }

    // ---------------------------------------------------------------- internal

    /** 去掉前导 v，保留 SemVer 预发布后缀（如 0.1.1-beta.2）。 */
    private fun normalizeVersion(raw: String): String {
        var s = raw.trim()
        if (s.startsWith("v", ignoreCase = true)) s = s.substring(1)
        return s.trim()
    }

    private data class SemVer(
        val major: Int,
        val minor: Int,
        val patch: Int,
        val pre: List<String>,
    )

    private fun parseSemVer(raw: String): SemVer {
        var s = normalizeVersion(raw)
        s = s.substringBefore('+') // SemVer build metadata 不参与优先级比较
        val dash = s.indexOf('-')
        val core = if (dash >= 0) s.substring(0, dash) else s
        val pre = if (dash >= 0) {
            s.substring(dash + 1).split('.').filter { it.isNotEmpty() }
        } else {
            emptyList()
        }
        val nums = core.split('.').map { it.trim().toIntOrNull() ?: 0 }
        return SemVer(
            major = nums.getOrElse(0) { 0 },
            minor = nums.getOrElse(1) { 0 },
            patch = nums.getOrElse(2) { 0 },
            pre = pre,
        )
    }

    /** 返回 >0 表示 a 优先级高于 b；遵循 SemVer 2.0.0 §11。 */
    private fun compareSemVer(a: SemVer, b: SemVer): Int {
        if (a.major != b.major) return a.major.compareTo(b.major)
        if (a.minor != b.minor) return a.minor.compareTo(b.minor)
        if (a.patch != b.patch) return a.patch.compareTo(b.patch)
        if (a.pre.isEmpty() && b.pre.isEmpty()) return 0
        if (a.pre.isEmpty()) return 1 // 稳定版 > 预发布版
        if (b.pre.isEmpty()) return -1
        val n = minOf(a.pre.size, b.pre.size)
        for (i in 0 until n) {
            val x = a.pre[i]
            val y = b.pre[i]
            val xn = x.toIntOrNull()
            val yn = y.toIntOrNull()
            when {
                xn != null && yn != null -> if (xn != yn) return xn.compareTo(yn)
                xn != null -> return -1 // 数字标识符优先级低于字母数字标识符
                yn != null -> return 1
                else -> {
                    val c = x.compareTo(y)
                    if (c != 0) return c
                }
            }
        }
        return a.pre.size.compareTo(b.pre.size)
    }

    private fun openConnection(url: String): HttpURLConnection {
        val conn = URI(url).toURL().openConnection() as HttpURLConnection
        conn.requestMethod = "GET"
        conn.connectTimeout = TIMEOUT_MS
        conn.readTimeout = TIMEOUT_MS
        conn.instanceFollowRedirects = true
        conn.setRequestProperty("User-Agent", USER_AGENT)
        conn.setRequestProperty("Accept", ACCEPT)
        return conn
    }

    private fun fetchLatestRelease(): UpdateInfo {
        val conn = openConnection(API_URL)
        try {
            val code = conn.responseCode
            if (code !in 200..299) throw IOException("GitHub API HTTP $code")
            val body = conn.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
            return parseRelease(body)
        } finally {
            runCatching { conn.disconnect() }
        }
    }

    private fun parseRelease(body: String): UpdateInfo {
        val json = JSONObject(body)
        val tag = json.optString("tag_name").ifBlank { json.optString("name") }
        if (tag.isBlank()) throw IOException("Release tag_name missing")
        val notes = json.optString("body", "")
        val htmlUrl = json.optString("html_url", "")

        var apkUrl = ""
        var sizeBytes = 0L
        val assets = json.optJSONArray("assets")
        if (assets != null) {
            for (i in 0 until assets.length()) {
                val asset = assets.optJSONObject(i) ?: continue
                val name = asset.optString("name", "")
                if (name.endsWith(".apk", ignoreCase = true)) {
                    apkUrl = asset.optString("browser_download_url", "")
                    sizeBytes = asset.optLong("size", 0L)
                    break
                }
            }
        }
        if (apkUrl.isBlank()) throw IOException("Release 未找到 APK 安装包")
        return UpdateInfo(
            version = normalizeVersion(tag),
            tag = tag,
            notes = notes,
            apkUrl = apkUrl,
            htmlUrl = htmlUrl,
            sizeBytes = sizeBytes,
        )
    }
}