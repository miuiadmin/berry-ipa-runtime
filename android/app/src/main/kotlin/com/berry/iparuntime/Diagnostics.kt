package com.berry.iparuntime

import android.app.Application
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Process
import android.os.StatFs
import android.util.Log
import androidx.core.content.FileProvider
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.PrintWriter
import java.io.RandomAccessFile
import java.io.StringWriter
import java.net.URLEncoder
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.TimeUnit
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlin.system.exitProcess

/**
 * 诊断与崩溃采集管理器（宿主壳层基础设施，不涉及任何 iOS 运行时逻辑）。
 *
 * 目录：Context.filesDir/diagnostics/
 *   session.log        原生层诊断日志（C++ 写）
 *   session.log.crash  原生崩溃记录（C++ 写，启动时轮转为 native-crash.txt）
 *   prev-session.log   上一次运行的原生日志
 *   ui.log             界面层诊断日志（当前）
 *   prev-ui.log        上一次运行的界面层日志
 *   native-crash.txt   原生崩溃记录
 *   java-crash.txt     Java 未捕获异常记录
 *   state.txt          会话状态：APP_START / LAUNCHING / FAILED / OK
 * 分享目录：Context.cacheDir/diag-share/
 */
object Diagnostics {
    data class Status(
        val kind: String,          // "ok" | "failed" | "native_crash" | "java_crash" | "unclean" | "unknown"
        val exitCode: Int,
        val launchLabel: String,
        val timestamp: Long,
        val lastLogTail: String,
    )

    private data class StateRecord(
        val kind: String,
        val timestamp: Long,
        val label: String,
        val exitCode: Int,
        val macho: String,
    )

    private const val DIR_NAME = "diagnostics"
    private const val SHARE_DIR_NAME = "diag-share"
    private const val MAX_TAIL_DEFAULT = 64 * 1024
    private const val CRASH_CAP = 64 * 1024
    private const val ENTRY_CAP = 512 * 1024
    private const val LOGCAT_CAP = 256 * 1024

    private val lock = Any()

    @Volatile private var appContext: Context? = null
    @Volatile private var pendingIssue: Boolean = false
    @Volatile private var handlerInstalled: Boolean = false

    // 上一会话状态（init 时从 state.txt 读入）
    @Volatile private var prevKind: String = ""
    @Volatile private var prevTimestamp: Long = 0L
    @Volatile private var prevLabel: String = ""
    @Volatile private var prevExitCode: Int = 0
    @Volatile private var prevMacho: String = ""

    // 本次会话最近一次启动记录
    @Volatile private var lastTimestamp: Long = 0L
    @Volatile private var lastLabel: String = ""
    @Volatile private var lastMacho: String = ""
    @Volatile private var lastExitCode: Int = 0

    // ------------------------------------------------------------------ init

    fun init(app: Application) {
        val base: Context = app.applicationContext ?: app
        appContext = base
        synchronized(lock) {
            val dir = runCatching { diagDir(base) }.getOrNull() ?: return
            val prev = readStateRecord(dir)
            if (prev != null) {
                prevKind = prev.kind
                prevTimestamp = prev.timestamp
                prevLabel = prev.label
                prevExitCode = prev.exitCode
                prevMacho = prev.macho
            } else {
                prevKind = ""
                prevTimestamp = 0L
                prevLabel = ""
                prevExitCode = 0
                prevMacho = ""
            }

            val crashFile = File(dir, "session.log.crash")
            val javaCrashFile = File(dir, "java-crash.txt")
            val hasNativeCrash = crashFile.isFile
            val hasJavaCrash = javaCrashFile.isFile
            pendingIssue = prev?.kind == "LAUNCHING" ||
                prev?.kind == "FAILED" ||
                hasNativeCrash ||
                hasJavaCrash

            val sessionLog = File(dir, "session.log")
            val uiLog = File(dir, "ui.log")
            if (hasNativeCrash) moveOverwrite(crashFile, File(dir, "native-crash.txt"))
            if (sessionLog.isFile) moveOverwrite(sessionLog, File(dir, "prev-session.log"))
            if (uiLog.isFile) moveOverwrite(uiLog, File(dir, "prev-ui.log"))

            val now = System.currentTimeMillis()
            writeState(dir, "APP_START|$now")
            val version = packageInfo(base).first
            runCatching {
                uiLog.writeText(
                    "[${timeOnly(now)}][ui][diag] app start ts=$now version=$version\n",
                    Charsets.UTF_8,
                )
            }
            if (BirNative.loaded) {
                runCatching { BirNative.diagInit(sessionLog.absolutePath) }
            }
            log(
                "diag",
                "app init ts=$now version=$version sdk=${Build.VERSION.SDK_INT} pendingIssue=$pendingIssue",
            )
            installCrashHandler(base)
        }
    }

    // ------------------------------------------------------------------- log

    fun log(tag: String, message: String) {
        appendUiLog(1, tag, message)
    }

    fun logLevel(level: Int, tag: String, message: String) {
        appendUiLog(mapNativeLevel(level), tag, message)
    }

    private fun appendUiLog(nativeLevel: Int, tag: String, message: String) {
        synchronized(lock) {
            val ctx = appContext
            if (ctx != null) {
                runCatching {
                    val dir = diagDir(ctx)
                    val line = "[${timeOnly(System.currentTimeMillis())}][ui][$tag] $message\n"
                    FileOutputStream(File(dir, "ui.log"), true).use { out ->
                        out.write(line.toByteArray(Charsets.UTF_8))
                    }
                }
            }
        }
        if (BirNative.loaded) {
            runCatching { BirNative.diagLog(nativeLevel, tag, message) }
        }
    }

    /** Android Log 级别（VERBOSE..ASSERT）→ 原生 diag 级别（0..4；0=verbose/debug,1=info,2=warn,3=error,4=fatal）。 */
    private fun mapNativeLevel(level: Int): Int = when (level) {
        Log.VERBOSE -> 0
        Log.DEBUG -> 0
        Log.INFO -> 1
        Log.WARN -> 2
        Log.ERROR -> 3
        Log.ASSERT -> 4
        else -> level.coerceIn(0, 4)
    }

    // ---------------------------------------------------------------- launch

    fun beginLaunch(label: String, machoPath: String) {
        val now = System.currentTimeMillis()
        synchronized(lock) {
            lastTimestamp = now
            lastLabel = label
            lastMacho = machoPath
            currentDir()?.let { dir ->
                writeState(
                    dir,
                    "LAUNCHING|$now|${sanitizeStateField(label)}|${sanitizeStateField(machoPath)}",
                )
            }
            log("session", "beginLaunch label=$label macho=$machoPath")
        }
    }

    fun endLaunch(exitCode: Int, label: String, machoPath: String) {
        val now = System.currentTimeMillis()
        val kind = if (exitCode == 0) "OK" else "FAILED"
        synchronized(lock) {
            lastTimestamp = now
            lastLabel = label
            lastMacho = machoPath
            lastExitCode = exitCode
            currentDir()?.let { dir ->
                writeState(
                    dir,
                    "$kind|$now|${sanitizeStateField(label)}|$exitCode|${sanitizeStateField(machoPath)}",
                )
            }
            log("session", "endLaunch exitCode=$exitCode label=$label macho=$machoPath")
        }
    }

    // ---------------------------------------------------------------- status

    fun currentStatus(context: Context): Status {
        val dir = runCatching { diagDir(context) }.getOrNull()
        val cur = dir?.let { readStateRecord(it) }
        val prev: StateRecord? = if (prevKind.isNotEmpty()) {
            StateRecord(prevKind, prevTimestamp, prevLabel, prevExitCode, prevMacho)
        } else null
        val effective: StateRecord? = if (cur != null && cur.kind != "APP_START") cur else (prev ?: cur)

        val hasNativeCrash = dir != null && File(dir, "native-crash.txt").isFile
        val hasJavaCrash = dir != null && File(dir, "java-crash.txt").isFile

        val kind: String = when {
            effective?.kind == "FAILED" -> "failed"
            hasNativeCrash -> "native_crash"
            hasJavaCrash -> "java_crash"
            pendingIssue -> "unclean"
            effective?.kind == "OK" || effective?.kind == "APP_START" -> "ok"
            else -> "unknown"
        }
        val exitCode: Int = when (effective?.kind) {
            "FAILED", "OK" -> effective.exitCode
            else -> if (prev != null) prev.exitCode else lastExitCode
        }
        val label: String = when {
            effective != null && effective.label.isNotBlank() -> effective.label
            prev != null && prev.label.isNotBlank() -> prev.label
            lastLabel.isNotBlank() -> lastLabel
            else -> ""
        }
        val timestamp: Long = when {
            effective != null && effective.timestamp > 0L -> effective.timestamp
            lastTimestamp > 0L -> lastTimestamp
            else -> 0L
        }
        return Status(
            kind = kind,
            exitCode = exitCode,
            launchLabel = label,
            timestamp = timestamp,
            lastLogTail = sessionLogTail(context),
        )
    }

    fun hasPendingIssue(context: Context): Boolean = pendingIssue

    fun acknowledgeIssue(context: Context) {
        pendingIssue = false
    }

    // ------------------------------------------------------------ device/app

    fun deviceSummary(context: Context): String {
        val (verName, verCode) = packageInfo(context)
        val freeMb = runCatching {
            StatFs(context.filesDir.absolutePath).availableBytes / (1024L * 1024L)
        }.getOrDefault(-1L)
        val abis = runCatching { Build.SUPPORTED_ABIS.joinToString(", ") }.getOrDefault("")
        return buildString {
            appendLine("App version: $verName")
            appendLine("versionCode: $verCode")
            appendLine("Core version: ${coreVersionText()}")
            appendLine("GPU backend: ${gpuText()}")
            appendLine("Device: ${Build.MANUFACTURER} ${Build.MODEL} (${Build.DEVICE})")
            appendLine("Android: ${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
            appendLine("ABIs: $abis")
            appendLine("Native library loaded: ${BirNative.loaded}")
            appendLine("Free storage: $freeMb MB")
        }.trimEnd()
    }

    fun installedAppsText(context: Context): String {
        val lines = runCatching { parseAppLines(rawInstalledApps(context)) }.getOrDefault(emptyList())
        return if (lines.isEmpty()) "(none)" else lines.joinToString("\n")
    }

    fun summaryText(context: Context): String {
        val now = System.currentTimeMillis()
        val status = currentStatus(context)
        val crash = crashText(context)
        val logTail = sessionLogTail(context)
        val apps = installedAppsText(context)
        return buildString {
            appendLine("Berry IPA Runtime Diagnostics")
            appendLine("Generated: ${fullTimestamp(now)}")
            appendLine()
            appendLine("=== Device & App ===")
            appendLine(deviceSummary(context))
            appendLine()
            appendLine("=== Last Session ===")
            appendLine("status: ${status.kind}")
            appendLine("launch label: ${status.launchLabel.ifBlank { "(none)" }}")
            appendLine("exit code: ${status.exitCode}")
            appendLine("timestamp: ${if (status.timestamp > 0L) fullTimestamp(status.timestamp) else "(unknown)"}")
            appendLine()
            appendLine("=== Installed Apps ===")
            appendLine(apps)
            appendLine()
            appendLine("=== Crash Record (tail) ===")
            appendLine(if (crash.isBlank()) "(none)" else crash.takeLast(4000))
            appendLine()
            appendLine("=== Session Log (tail) ===")
            appendLine(if (logTail.isBlank()) "(none)" else logTail.takeLast(8000))
        }.trimEnd()
    }

    fun crashText(context: Context): String {
        val dir = runCatching { diagDir(context) }.getOrNull() ?: return ""
        val parts = listOf(
            readTail(File(dir, "native-crash.txt"), CRASH_CAP),
            readTail(File(dir, "java-crash.txt"), CRASH_CAP),
        ).filter { it.isNotEmpty() }
        return parts.joinToString("\n\n")
    }

    fun sessionLogTail(context: Context, maxBytes: Int = MAX_TAIL_DEFAULT): String {
        val dir = runCatching { diagDir(context) }.getOrNull() ?: return ""
        val session = readTail(File(dir, "session.log"), maxBytes)
        if (session.isNotEmpty()) return session
        val ui = readTail(File(dir, "ui.log"), maxBytes)
        if (ui.isNotEmpty()) return ui
        if (BirNative.loaded) {
            return runCatching { BirNative.diagTail(maxBytes) }.getOrNull().orEmpty()
        }
        return ""
    }

    fun previousSessionLogTail(context: Context, maxBytes: Int = MAX_TAIL_DEFAULT): String {
        val dir = runCatching { diagDir(context) }.getOrNull() ?: return ""
        return readTail(File(dir, "prev-session.log"), maxBytes)
    }

    // ---------------------------------------------------------------- export

    fun buildZip(context: Context): File {
        val shareDir = runCatching { File(context.cacheDir, SHARE_DIR_NAME).apply { mkdirs() } }
            .getOrElse { File(context.cacheDir, SHARE_DIR_NAME) }
        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
        val zipFile = File(shareDir, "berry-diagnostics-$stamp.zip")

        runCatching {
            val dir = diagDir(context)
            val now = System.currentTimeMillis()
            val status = currentStatus(context)
            val (verName, verCode) = packageInfo(context)
            val core = coreVersionText()
            val rawApps = rawInstalledApps(context)
            val installedCount = parseAppLines(rawApps).size
            val installedApps = installedAppsText(context)
            val logcat = captureLogcat()
            val nativeCrashExists = File(dir, "native-crash.txt").isFile
            val javaCrashExists = File(dir, "java-crash.txt").isFile

            val fileEntries = listOf(
                "session.log",
                "prev-session.log",
                "ui.log",
                "prev-ui.log",
                "native-crash.txt",
                "java-crash.txt",
            ).filter { File(dir, it).isFile }

            val filesList = buildList {
                add("README.txt")
                add("summary.txt")
                add("meta.json")
                addAll(fileEntries)
                if (logcat.isNotEmpty()) add("logcat.txt")
                add("installed-apps.txt")
            }

            val meta = JSONObject().apply {
                put("timestamp", now)
                put("appVersion", verName)
                put("versionCode", verCode)
                put("coreVersion", core)
                put("device", "${Build.MANUFACTURER} ${Build.MODEL}".trim())
                put("androidRelease", Build.VERSION.RELEASE)
                put("sdkInt", Build.VERSION.SDK_INT)
                put("abis", JSONArray(Build.SUPPORTED_ABIS.toList()))
                put("statusKind", status.kind)
                put("exitCode", status.exitCode)
                put("launchLabel", status.launchLabel)
                put("hasNativeCrash", nativeCrashExists)
                put("hasJavaCrash", javaCrashExists)
                put("installedAppsCount", installedCount)
                put("files", JSONArray(filesList))
            }

            ZipOutputStream(FileOutputStream(zipFile).buffered()).use { zos ->
                fun putBytes(entryName: String, bytes: ByteArray) {
                    zos.putNextEntry(ZipEntry(entryName))
                    zos.write(bytes)
                    zos.closeEntry()
                }

                fun putText(entryName: String, text: String) =
                    putBytes(entryName, text.toByteArray(Charsets.UTF_8))

                fun putFileEntry(entryName: String) {
                    val bytes = readTailBytes(File(dir, entryName), ENTRY_CAP) ?: return
                    putBytes(entryName, bytes)
                }

                putText("README.txt", readmeText(now, status))
                putText("summary.txt", summaryText(context))
                putText("meta.json", meta.toString(2))
                fileEntries.forEach { putFileEntry(it) }
                if (logcat.isNotEmpty()) putText("logcat.txt", logcat)
                putText("installed-apps.txt", installedApps)
            }
        }
        return zipFile
    }

    fun exportZipToUri(context: Context, uri: Uri): Boolean = runCatching {
        val zip = buildZip(context)
        val out = context.contentResolver.openOutputStream(uri) ?: return@runCatching false
        out.use { o ->
            zip.inputStream().use { input -> input.copyTo(o) }
        }
        true
    }.getOrDefault(false)

    fun shareZip(context: Context, zip: File) {
        runCatching {
            val uri = FileProvider.getUriForFile(context, context.packageName + ".fileprovider", zip)
            val send = Intent(Intent.ACTION_SEND).apply {
                type = "application/zip"
                putExtra(Intent.EXTRA_STREAM, uri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
            }
            val chooser = Intent.createChooser(
                send,
                context.getString(R.string.diag_bundle_share_title),
            ).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            context.startActivity(chooser)
        }
    }

    fun copyToClipboard(context: Context, text: String) {
        runCatching {
            val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return@runCatching
            cm.setPrimaryClip(ClipData.newPlainText("Berry Diagnostics", text))
        }
    }

    fun issueUrl(context: Context): String {
        val version = packageInfo(context).first
        val title = runCatching { context.getString(R.string.diag_report_title) }
            .getOrDefault("Diagnostics report") + " ($version)"
        val body = summaryText(context).take(1600)
        return "https://github.com/miuiadmin/berry-ipa-runtime/issues/new?title=" +
            URLEncoder.encode(title, "UTF-8") +
            "&body=" +
            URLEncoder.encode(body, "UTF-8")
    }

    fun clear(context: Context) {
        synchronized(lock) {
            val dir = runCatching { diagDir(context) }.getOrNull() ?: return
            listOf(
                "native-crash.txt",
                "java-crash.txt",
                "prev-session.log",
                "prev-ui.log",
            ).forEach { name ->
                runCatching { File(dir, name).delete() }
            }
            runCatching { File(dir, "ui.log").writeText("", Charsets.UTF_8) }
            pendingIssue = false
            prevKind = ""
            prevTimestamp = 0L
            prevLabel = ""
            prevExitCode = 0
            prevMacho = ""
            lastTimestamp = 0L
            lastLabel = ""
            lastMacho = ""
            lastExitCode = 0
            if (BirNative.loaded) {
                runCatching { BirNative.diagInit(File(dir, "session.log").absolutePath) }
            }
            writeState(dir, "APP_START|${System.currentTimeMillis()}")
            log("diag", "diagnostics cleared")
        }
    }

    // ------------------------------------------------------- crash capturing

    private fun installCrashHandler(base: Context) {
        if (handlerInstalled) return
        handlerInstalled = true
        val ctx = base.applicationContext ?: base
        val previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { thread, throwable ->
            runCatching { recordJavaCrash(ctx, thread, throwable) }
            if (previous != null) {
                runCatching { previous.uncaughtException(thread, throwable) }
            } else {
                runCatching {
                    Process.killProcess(Process.myPid())
                    exitProcess(1)
                }
            }
        }
    }

    private fun recordJavaCrash(context: Context, thread: Thread, throwable: Throwable) {
        val now = System.currentTimeMillis()
        val dir = runCatching { diagDir(context) }.getOrNull() ?: return
        val sw = StringWriter()
        runCatching { throwable.printStackTrace(PrintWriter(sw)) }
        val tail = runCatching { sessionLogTail(context) }.getOrDefault("")
        val device = runCatching { deviceSummary(context) }.getOrDefault("")
        val state = readStateRecord(dir)
        val label = when {
            state != null && state.kind == "LAUNCHING" && state.label.isNotBlank() -> state.label
            prevLabel.isNotBlank() -> prevLabel
            else -> ""
        }
        val macho = when {
            state != null && state.kind == "LAUNCHING" && state.macho.isNotBlank() -> state.macho
            prevMacho.isNotBlank() -> prevMacho
            else -> ""
        }

        val text = buildString {
            append("=== Java Uncaught Exception ===\n")
            append(fullTimestamp(now)).append(" (").append(now).append(")\n")
            append("Thread: ").append(thread.name).append('\n')
            append(sw.toString())
            if (!sw.toString().endsWith("\n")) append('\n')
            append("\n=== Device ===\n")
            append(device).append('\n')
            append("\n=== Last native log tail ===\n")
            append(tail)
            if (!tail.endsWith("\n")) append('\n')
        }

        synchronized(lock) {
            runCatching { File(dir, "java-crash.txt").writeText(text, Charsets.UTF_8) }
            runCatching {
                FileOutputStream(File(dir, "ui.log"), true).use { out ->
                    out.write(text.toByteArray(Charsets.UTF_8))
                }
            }
            writeState(dir, "FAILED|$now|${sanitizeStateField(label)}|1|${sanitizeStateField(macho)}")
            prevKind = "FAILED"
            prevTimestamp = now
            prevLabel = label
            prevExitCode = 1
            prevMacho = macho
        }
    }

    // ---------------------------------------------------------------- helpers

    private fun diagDir(context: Context): File {
        val dir = File(context.filesDir, DIR_NAME)
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    private fun currentDir(): File? {
        val ctx = appContext ?: return null
        return runCatching { diagDir(ctx) }.getOrNull()
    }

    private fun writeState(dir: File, value: String) {
        runCatching { File(dir, "state.txt").writeText(value + "\n", Charsets.UTF_8) }
    }

    private fun readStateRecord(dir: File): StateRecord? {
        val raw = runCatching { File(dir, "state.txt").readText(Charsets.UTF_8) }.getOrNull() ?: return null
        val line = raw.lineSequence().firstOrNull { it.isNotBlank() }?.trim() ?: return null
        val p = line.split('|')
        if (p.isEmpty()) return null
        return when (p[0]) {
            "APP_START" -> StateRecord(
                kind = "APP_START",
                timestamp = p.getOrNull(1)?.toLongOrNull() ?: 0L,
                label = "",
                exitCode = 0,
                macho = "",
            )
            "LAUNCHING" -> StateRecord(
                kind = "LAUNCHING",
                timestamp = p.getOrNull(1)?.toLongOrNull() ?: 0L,
                label = p.getOrNull(2).orEmpty(),
                exitCode = 0,
                macho = p.getOrNull(3).orEmpty(),
            )
            "FAILED" -> StateRecord(
                kind = "FAILED",
                timestamp = p.getOrNull(1)?.toLongOrNull() ?: 0L,
                label = p.getOrNull(2).orEmpty(),
                exitCode = p.getOrNull(3)?.toIntOrNull() ?: 1,
                macho = p.getOrNull(4).orEmpty(),
            )
            "OK" -> StateRecord(
                kind = "OK",
                timestamp = p.getOrNull(1)?.toLongOrNull() ?: 0L,
                label = p.getOrNull(2).orEmpty(),
                exitCode = p.getOrNull(3)?.toIntOrNull() ?: 0,
                macho = p.getOrNull(4).orEmpty(),
            )
            else -> null
        }
    }

    private fun sanitizeStateField(value: String): String =
        value.replace('|', '/').replace('\n', ' ').replace('\r', ' ')

    private fun moveOverwrite(src: File, dst: File) {
        runCatching {
            if (dst.exists()) dst.delete()
            if (!src.renameTo(dst)) {
                src.copyTo(dst, overwrite = true)
                src.delete()
            }
        }
    }

    private fun readTailBytes(file: File, maxBytes: Int): ByteArray? {
        if (!file.isFile) return null
        return runCatching {
            val len = file.length()
            if (len <= 0L) return@runCatching ByteArray(0)
            val start = maxOf(0L, len - maxBytes.toLong())
            val count = (len - start).toInt()
            val buf = ByteArray(count)
            RandomAccessFile(file, "r").use { raf ->
                raf.seek(start)
                raf.readFully(buf)
            }
            buf
        }.getOrNull()
    }

    private fun readTail(file: File, maxBytes: Int): String {
        val bytes = readTailBytes(file, maxBytes) ?: return ""
        if (bytes.isEmpty()) return ""
        return String(bytes, Charsets.UTF_8)
    }

    private fun packageInfo(context: Context): Pair<String, Long> = runCatching {
        val pm = context.packageManager
        val info = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            pm.getPackageInfo(context.packageName, PackageManager.PackageInfoFlags.of(0))
        } else {
            @Suppress("DEPRECATION")
            pm.getPackageInfo(context.packageName, 0)
        }
        val name = info.versionName?.takeIf { it.isNotBlank() } ?: "0.0.0"
        val code = info.longVersionCode
        name to code
    }.getOrDefault("0.0.0" to 0L)

    private fun coreVersionText(): String {
        if (!BirNative.loaded) return "unavailable"
        return runCatching { BirNative.version() }.getOrNull()?.takeIf { it.isNotBlank() } ?: "unknown"
    }

    private fun gpuText(): String {
        if (!BirNative.loaded) return "unavailable"
        return runCatching { BirNative.gpuName() }.getOrNull()?.takeIf { it.isNotBlank() } ?: "unknown"
    }

    private fun rawInstalledApps(context: Context): String {
        if (!BirNative.loaded) return ""
        return runCatching { BirNative.listApps(context.filesDir.absolutePath, "default") }
            .getOrNull()
            .orEmpty()
    }

    private fun parseAppLines(raw: String): List<String> =
        raw.lineSequence()
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .mapNotNull { line ->
                val p = line.split('|')
                if (p.size < 5) {
                    null
                } else {
                    val bundle = p[0].trim()
                    val label = p[1].trim()
                    val version = p[2].trim()
                    val minIos = p[3].trim()
                    val macho = p[4].trim()
                    val name = if (label.isNotEmpty()) "$label ($bundle)" else bundle
                    buildString {
                        append(name).append(" v").append(version)
                        if (minIos.isNotEmpty()) append(" miniOS=").append(minIos)
                        if (macho.isNotEmpty()) append("\n    ").append(macho)
                    }
                }
            }
            .toList()

    private fun captureLogcat(): String = runCatching {
        val pb = ProcessBuilder(
            "logcat", "-d", "-v", "threadtime", "-t", "800", "--pid", Process.myPid().toString(),
        )
        pb.redirectErrorStream(true)
        val proc = pb.start()
        val out = ByteArrayOutputStream()
        try {
            proc.inputStream.use { input ->
                val buf = ByteArray(8192)
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    out.write(buf, 0, n)
                    if (out.size() >= LOGCAT_CAP) break
                }
            }
            runCatching { proc.waitFor(2, TimeUnit.SECONDS) }
        } finally {
            runCatching { proc.destroy() }
        }
        val bytes = out.toByteArray()
        val capped = if (bytes.size > LOGCAT_CAP) {
            bytes.copyOfRange(bytes.size - LOGCAT_CAP, bytes.size)
        } else {
            bytes
        }
        String(capped, Charsets.UTF_8)
    }.getOrDefault("")

    private fun readmeText(now: Long, status: Status): String = buildString {
        appendLine("Berry IPA Runtime Diagnostics Bundle")
        appendLine("Generated: ${fullTimestamp(now)}")
        appendLine("Status: ${status.kind}")
        appendLine("Launch label: ${status.launchLabel.ifBlank { "(none)" }}")
        appendLine("Exit code: ${status.exitCode}")
        appendLine()
        appendLine("Files:")
        appendLine("  summary.txt        文本摘要")
        appendLine("  meta.json          结构化元数据")
        appendLine("  session.log        原生层诊断日志（当前）")
        appendLine("  prev-session.log   原生层诊断日志（上一次运行）")
        appendLine("  ui.log             界面层诊断日志（当前）")
        appendLine("  prev-ui.log        界面层诊断日志（上一次运行）")
        appendLine("  native-crash.txt   原生崩溃记录（如有）")
        appendLine("  java-crash.txt     Java 未捕获异常记录（如有）")
        appendLine("  logcat.txt         系统 logcat 片段（最近 800 行）")
        appendLine("  installed-apps.txt 已安装应用列表")
        appendLine()
        appendLine("本压缩包只包含诊断信息，不包含账号凭据。")
    }

    private fun timeOnly(ts: Long): String =
        SimpleDateFormat("HH:mm:ss.SSS", Locale.US).format(Date(ts))

    private fun fullTimestamp(ts: Long): String =
        SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(Date(ts))
}
