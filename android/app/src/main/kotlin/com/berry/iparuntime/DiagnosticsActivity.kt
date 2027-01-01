package com.berry.iparuntime

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowBack
import androidx.compose.material.icons.rounded.BugReport
import androidx.compose.material.icons.rounded.ContentCopy
import androidx.compose.material.icons.rounded.DeleteOutline
import androidx.compose.material.icons.rounded.FolderZip
import androidx.compose.material.icons.rounded.Refresh
import androidx.compose.material.icons.rounded.Share
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LargeTopAppBar
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.ui.AppLocaleHelper
import com.berry.iparuntime.ui.BerryMaterialTheme
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.Executors

/**
 * 全屏 Material Design 3 Expressive 诊断与反馈页：
 * - 展示当前运行状态、设备与版本信息、崩溃记录与最近会话日志；
 * - 支持复制诊断摘要、保存 / 分享诊断包（ZIP）、打开 GitHub Issue 与清空本地诊断数据；
 * - 全部诊断数据读写都经由 Diagnostics（Track B）与 C++20 `core/`，本页只负责呈现与交互。
 */
class DiagnosticsActivity : ComponentActivity() {

    private data class Snapshot(
        val status: Diagnostics.Status?,
        val crashText: String,
        val sessionLog: String,
        val prevLog: String,
        val deviceText: String,
    )

    private val io = Executors.newSingleThreadExecutor()

    private var statusState by mutableStateOf<Diagnostics.Status?>(null)
    private var crashState by mutableStateOf("")
    private var sessionLogState by mutableStateOf("")
    private var prevLogState by mutableStateOf("")
    private var deviceState by mutableStateOf("")
    private var snackTicket by mutableStateOf(0L)
    private var snackText by mutableStateOf("")

    private val createZipLauncher =
        registerForActivityResult(ActivityResultContracts.CreateDocument("application/zip")) { uri ->
            if (uri == null) return@registerForActivityResult
            io.execute {
                val ok = runCatching { Diagnostics.exportZipToUri(this, uri) }.getOrDefault(false)
                runOnUiThread {
                    if (!isDestroyed) {
                        showSnack(getString(if (ok) R.string.diag_zip_saved else R.string.diag_zip_failed))
                    }
                }
            }
        }

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocaleHelper.wrapContext(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        // 进入页面即拍下当前快照，随后确认异常提示（首页横幅随之消除）
        applySnapshot(readSnapshot())
        runCatching { Diagnostics.acknowledgeIssue(this) }

        setContent {
            BerryMaterialTheme {
                val snackbarHostState = remember { SnackbarHostState() }
                LaunchedEffect(snackTicket) {
                    if (snackTicket > 0L && snackText.isNotBlank()) {
                        snackbarHostState.showSnackbar(snackText)
                    }
                }
                DiagnosticsScreen(
                    status = statusState,
                    crashText = crashState,
                    sessionLog = sessionLogState,
                    prevLog = prevLogState,
                    deviceText = deviceState,
                    snackbarHostState = snackbarHostState,
                    onBack = { finish() },
                    onRefresh = { reloadAsync() },
                    onCopySummary = {
                        runCatching {
                            Diagnostics.copyToClipboard(
                                this@DiagnosticsActivity,
                                Diagnostics.summaryText(this@DiagnosticsActivity),
                            )
                        }
                        showSnack(getString(R.string.diag_copied))
                    },
                    onSaveZip = { createZipLauncher.launch(suggestedZipName()) },
                    onShareZip = { shareZipAsync() },
                    onOpenIssue = { openIssue() },
                    onClear = { clearAsync() },
                    onCopyText = { text ->
                        runCatching {
                            Diagnostics.copyToClipboard(this@DiagnosticsActivity, text)
                        }
                        showSnack(getString(R.string.diag_copied))
                    },
                )
            }
        }
    }

    override fun onDestroy() {
        io.shutdownNow()
        super.onDestroy()
    }

    private fun showSnack(text: String) {
        snackText = text
        snackTicket += 1L
    }

    private fun suggestedZipName(): String {
        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
        return "berry-diagnostics-$stamp.zip"
    }

    private fun readSnapshot(): Snapshot = Snapshot(
        status = runCatching { Diagnostics.currentStatus(this) }.getOrNull(),
        crashText = runCatching { Diagnostics.crashText(this) }.getOrDefault(""),
        sessionLog = runCatching { Diagnostics.sessionLogTail(this) }.getOrDefault(""),
        prevLog = runCatching { Diagnostics.previousSessionLogTail(this) }.getOrDefault(""),
        deviceText = runCatching { Diagnostics.deviceSummary(this) }.getOrDefault(""),
    )

    private fun applySnapshot(s: Snapshot) {
        statusState = s.status
        crashState = s.crashText
        sessionLogState = s.sessionLog
        prevLogState = s.prevLog
        deviceState = s.deviceText
    }

    private fun reloadAsync() {
        io.execute {
            val snap = readSnapshot()
            runOnUiThread {
                if (!isDestroyed) applySnapshot(snap)
            }
        }
    }

    private fun shareZipAsync() {
        io.execute {
            val zip = runCatching { Diagnostics.buildZip(this) }.getOrNull()
            runOnUiThread {
                if (isDestroyed) return@runOnUiThread
                if (zip == null) {
                    showSnack(getString(R.string.diag_zip_failed))
                    return@runOnUiThread
                }
                val ok = runCatching { Diagnostics.shareZip(this, zip) }.isSuccess
                if (!ok) showSnack(getString(R.string.diag_zip_failed))
            }
        }
    }

    private fun openIssue() {
        runCatching {
            startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(Diagnostics.issueUrl(this))))
        }
    }

    private fun clearAsync() {
        io.execute {
            runCatching { Diagnostics.clear(this) }
            val snap = readSnapshot()
            runOnUiThread {
                if (isDestroyed) return@runOnUiThread
                applySnapshot(snap)
                showSnack(getString(R.string.diag_clear_done))
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun DiagnosticsScreen(
    status: Diagnostics.Status?,
    crashText: String,
    sessionLog: String,
    prevLog: String,
    deviceText: String,
    snackbarHostState: SnackbarHostState,
    onBack: () -> Unit,
    onRefresh: () -> Unit,
    onCopySummary: () -> Unit,
    onSaveZip: () -> Unit,
    onShareZip: () -> Unit,
    onOpenIssue: () -> Unit,
    onClear: () -> Unit,
    onCopyText: (String) -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()
    var showClearConfirm by remember { mutableStateOf(false) }

    Scaffold(
        modifier = Modifier
            .fillMaxSize()
            .nestedScroll(scrollBehavior.nestedScrollConnection),
        containerColor = MaterialTheme.colorScheme.surface,
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            LargeTopAppBar(
                title = {
                    Text(
                        text = stringResource(R.string.diag_title),
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Rounded.ArrowBack,
                            contentDescription = stringResource(R.string.settings_back),
                        )
                    }
                },
                actions = {
                    IconButton(onClick = onRefresh) {
                        Icon(
                            imageVector = Icons.Rounded.Refresh,
                            contentDescription = stringResource(R.string.diag_refresh),
                        )
                    }
                },
                scrollBehavior = scrollBehavior,
                colors = TopAppBarDefaults.largeTopAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                ),
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding)
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 16.dp)
                .padding(bottom = 28.dp),
            verticalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            StatusTonalCard(status = status)
            ActionsCard(
                onCopySummary = onCopySummary,
                onSaveZip = onSaveZip,
                onShareZip = onShareZip,
                onOpenIssue = onOpenIssue,
                onRequestClear = { showClearConfirm = true },
            )
            DeviceCard(deviceText = deviceText)
            CrashRecordCard(crashText = crashText, onCopyText = onCopyText)
            SessionLogCard(sessionLog = sessionLog, prevLog = prevLog, onCopyText = onCopyText)
        }
    }

    if (showClearConfirm) {
        AlertDialog(
            onDismissRequest = { showClearConfirm = false },
            title = { Text(stringResource(R.string.diag_clear)) },
            text = { Text(stringResource(R.string.diag_clear_confirm)) },
            confirmButton = {
                TextButton(
                    onClick = {
                        showClearConfirm = false
                        onClear()
                    },
                ) {
                    Text(stringResource(R.string.diag_confirm))
                }
            },
            dismissButton = {
                TextButton(onClick = { showClearConfirm = false }) {
                    Text(stringResource(R.string.diag_cancel))
                }
            },
            shape = RoundedCornerShape(28.dp),
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
        )
    }
}

@Composable
private fun StatusTonalCard(status: Diagnostics.Status?) {
    val kind = status?.kind.orEmpty()
    val isCrashed = kind == "native_crash" || kind == "java_crash" || kind == "unclean"
    val container = when {
        kind == "ok" -> MaterialTheme.colorScheme.primaryContainer
        kind == "failed" -> MaterialTheme.colorScheme.errorContainer
        isCrashed -> MaterialTheme.colorScheme.tertiaryContainer
        else -> MaterialTheme.colorScheme.surfaceContainerHigh
    }
    val content = when {
        kind == "ok" -> MaterialTheme.colorScheme.onPrimaryContainer
        kind == "failed" -> MaterialTheme.colorScheme.onErrorContainer
        isCrashed -> MaterialTheme.colorScheme.onTertiaryContainer
        else -> MaterialTheme.colorScheme.onSurface
    }
    val headlineRes = when {
        kind == "ok" -> R.string.diag_status_ok
        kind == "failed" -> R.string.diag_status_failed
        isCrashed -> R.string.diag_status_crashed
        else -> R.string.diag_status_unknown
    }
    val exitCode = status?.exitCode ?: 0
    val showExitCode = kind == "failed" || exitCode != 0
    val launchLabel = status?.launchLabel.orEmpty()

    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = container, contentColor = content),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                text = stringResource(R.string.diag_status_title),
                style = MaterialTheme.typography.labelMedium,
                color = content.copy(alpha = 0.78f),
            )
            Text(
                text = stringResource(headlineRes),
                style = MaterialTheme.typography.headlineSmall,
                fontWeight = FontWeight.SemiBold,
            )
            if (showExitCode) {
                Text(
                    text = stringResource(R.string.session_error_code, exitCode),
                    style = MaterialTheme.typography.bodyMedium,
                )
            }
            if (launchLabel.isNotBlank()) {
                Text(
                    text = launchLabel,
                    style = MaterialTheme.typography.bodyMedium,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

@Composable
private fun ActionsCard(
    onCopySummary: () -> Unit,
    onSaveZip: () -> Unit,
    onShareZip: () -> Unit,
    onOpenIssue: () -> Unit,
    onRequestClear: () -> Unit,
) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Button(
                onClick = onCopySummary,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.ContentCopy, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.diag_copy_summary), fontWeight = FontWeight.Medium)
            }
            FilledTonalButton(
                onClick = onSaveZip,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.FolderZip, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.diag_save_zip), fontWeight = FontWeight.Medium)
            }
            FilledTonalButton(
                onClick = onShareZip,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.Share, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.diag_share_zip), fontWeight = FontWeight.Medium)
            }
            FilledTonalButton(
                onClick = onOpenIssue,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.BugReport, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.diag_issue_btn), fontWeight = FontWeight.Medium)
            }
            OutlinedButton(
                onClick = onRequestClear,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.DeleteOutline, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.diag_clear), fontWeight = FontWeight.Medium)
            }
        }
    }
}

@Composable
private fun InfoSectionCard(title: String, content: @Composable () -> Unit) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Text(
                text = title,
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            content()
        }
    }
}

@Composable
private fun LogBox(text: String, height: Dp) {
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .height(height)
            .background(MaterialTheme.colorScheme.surfaceContainerHighest, RoundedCornerShape(16.dp))
            .verticalScroll(rememberScrollState())
            .padding(12.dp),
    ) {
        SelectionContainer {
            Text(
                text = text,
                style = MaterialTheme.typography.bodySmall,
                fontFamily = FontFamily.Monospace,
                color = MaterialTheme.colorScheme.onSurface,
            )
        }
    }
}

@Composable
private fun DeviceCard(deviceText: String) {
    InfoSectionCard(title = stringResource(R.string.diag_device_title)) {
        SelectionContainer {
            Text(
                text = deviceText.ifBlank { "—" },
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun CrashRecordCard(crashText: String, onCopyText: (String) -> Unit) {
    InfoSectionCard(title = stringResource(R.string.diag_crash_title)) {
        if (crashText.isBlank()) {
            Text(
                text = stringResource(R.string.diag_no_crash),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            LogBox(text = crashText, height = 220.dp)
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(onClick = { onCopyText(crashText) }) {
                    Icon(Icons.Rounded.ContentCopy, contentDescription = null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.diag_copy_logs))
                }
            }
        }
    }
}

@Composable
private fun SessionLogCard(sessionLog: String, prevLog: String, onCopyText: (String) -> Unit) {
    val prevLabel = stringResource(R.string.diag_prev_session)
    val combined = buildString {
        append(sessionLog)
        if (prevLog.isNotBlank()) {
            append("\n\n--- ")
            append(prevLabel)
            append(" ---\n")
            append(prevLog)
        }
    }
    InfoSectionCard(title = stringResource(R.string.diag_log_title)) {
        if (combined.isBlank()) {
            Text(
                text = stringResource(R.string.diag_empty_logs),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            LogBox(text = combined, height = 320.dp)
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(onClick = { onCopyText(combined) }) {
                    Icon(Icons.Rounded.ContentCopy, contentDescription = null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.diag_copy_logs))
                }
            }
        }
    }
}
