package com.berry.iparuntime

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowBack
import androidx.compose.material.icons.rounded.Autorenew
import androidx.compose.material.icons.rounded.CheckCircle
import androidx.compose.material.icons.rounded.Download
import androidx.compose.material.icons.rounded.ErrorOutline
import androidx.compose.material.icons.rounded.OpenInNew
import androidx.compose.material.icons.rounded.Refresh
import androidx.compose.material.icons.rounded.SystemUpdate
import androidx.compose.material.icons.rounded.WarningAmber
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LargeTopAppBar
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.ui.AppLocaleHelper
import com.berry.iparuntime.ui.BerryMaterialTheme
import java.io.File
import java.util.Locale
import java.util.concurrent.Executors

private enum class UpdatePhase {
    CHECKING,
    UP_TO_DATE,
    AVAILABLE,
    DOWNLOADING,
    DOWNLOADED,
    PERMISSION,
    ERROR,
}

/**
 * 全屏 Material Design 3 Expressive 软件更新页：
 * - 自动查询 GitHub Releases 最新版本（后台线程 + 状态驱动 Compose）；
 * - 流式下载 APK（.part 原子改名）→ 安装未知应用授权 → 调起系统安装器；
 * - 自动检查更新开关与浏览器打开发布页。
 */
class UpdateActivity : ComponentActivity() {

    private val executor = Executors.newSingleThreadExecutor()

    private var phase by mutableStateOf(UpdatePhase.CHECKING)
    private var info by mutableStateOf<UpdateInfo?>(null)
    private var downloadProgress by mutableStateOf(0)
    private var errorDetail by mutableStateOf<String?>(null)
    private var downloadError by mutableStateOf(false)
    private var autoCheck by mutableStateOf(true)
    private var downloadedFile: File? = null
    private var checkInFlight = false

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocaleHelper.wrapContext(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        autoCheck = UpdateChecker.isAutoCheckEnabled(this)
        val currentVersion = UpdateChecker.currentVersion(this)

        setContent {
            BerryMaterialTheme {
                UpdateScreen(
                    currentVersion = currentVersion,
                    phase = phase,
                    info = info,
                    progress = downloadProgress,
                    errorDetail = errorDetail,
                    downloadError = downloadError,
                    autoCheck = autoCheck,
                    onToggleAutoCheck = { enabled ->
                        autoCheck = enabled
                        UpdateChecker.setAutoCheckEnabled(this, enabled)
                    },
                    onCheck = { startCheck() },
                    onRetry = { retry() },
                    onDownload = { target -> startDownload(target) },
                    onInstall = { requestInstall() },
                    onGrantPermission = { UpdateChecker.openInstallPermissionSettings(this) },
                    onOpenBrowser = { url -> openBrowser(url) },
                    onNavigateBack = { finish() },
                )
            }
        }

        startCheck()
    }

    override fun onResume() {
        super.onResume()
        // 从「安装未知应用」授权页返回：若文件已就绪且已授权，自动调起安装。
        if (phase == UpdatePhase.PERMISSION) {
            val file = downloadedFile
            if (file != null && file.isFile && UpdateChecker.canInstallUnknownApps(this)) {
                phase = UpdatePhase.DOWNLOADED
                UpdateChecker.installApk(this, file)
            }
        }
    }

    override fun onDestroy() {
        super.onDestroy()
        executor.shutdownNow()
    }

    private fun startCheck() {
        if (checkInFlight) return
        checkInFlight = true
        downloadError = false
        errorDetail = null
        downloadProgress = 0
        phase = UpdatePhase.CHECKING

        executor.execute {
            val result = UpdateChecker.checkLatestBlocking(this)
            runOnUiThread {
                checkInFlight = false
                if (isFinishing || isDestroyed) return@runOnUiThread
                result.onSuccess { found ->
                    if (found == null) {
                        info = null
                        phase = UpdatePhase.UP_TO_DATE
                    } else {
                        info = found
                        val existing = apkFileFor(found)
                        val sizeMatches = found.sizeBytes <= 0L || existing.length() == found.sizeBytes
                        if (existing.isFile && existing.length() > 0L && sizeMatches) {
                            downloadedFile = existing
                            phase = if (UpdateChecker.canInstallUnknownApps(this)) {
                                UpdatePhase.DOWNLOADED
                            } else {
                                UpdatePhase.PERMISSION
                            }
                        } else {
                            downloadedFile = null
                            phase = UpdatePhase.AVAILABLE
                        }
                    }
                }.onFailure { err ->
                    errorDetail = err.message
                    downloadError = false
                    phase = UpdatePhase.ERROR
                }
            }
        }
    }

    private fun retry() {
        val target = info
        if (downloadError && target != null && target.apkUrl.isNotBlank()) {
            startDownload(target)
        } else {
            startCheck()
        }
    }

    private fun apkFileFor(target: UpdateInfo): File =
        File(File(filesDir, "updates"), "berry-ipa-runtime-${target.version}.apk")

    private fun startDownload(target: UpdateInfo) {
        if (target.apkUrl.isBlank()) {
            downloadError = true
            errorDetail = null
            phase = UpdatePhase.ERROR
            return
        }
        downloadError = false
        errorDetail = null
        downloadProgress = 0
        phase = UpdatePhase.DOWNLOADING

        executor.execute {
            val dest = apkFileFor(target)
            val ok = UpdateChecker.downloadApkBlocking(target.apkUrl, dest) { pct ->
                runOnUiThread {
                    if (!isFinishing && !isDestroyed && phase == UpdatePhase.DOWNLOADING) {
                        downloadProgress = pct.coerceIn(0, 100)
                    }
                }
            }
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                if (ok) {
                    downloadedFile = dest
                    downloadProgress = 100
                    // 提前申请「安装未知应用」权限：未授权先进入授权引导，返回后自动调起系统安装器。
                    phase = if (UpdateChecker.canInstallUnknownApps(this)) {
                        UpdatePhase.DOWNLOADED
                    } else {
                        UpdatePhase.PERMISSION
                    }
                } else {
                    downloadError = true
                    errorDetail = null
                    phase = UpdatePhase.ERROR
                }
            }
        }
    }

    private fun requestInstall() {
        val file = downloadedFile ?: return
        if (!file.isFile) return
        if (UpdateChecker.canInstallUnknownApps(this)) {
            UpdateChecker.installApk(this, file)
        } else {
            // 未授权时直接跳转系统「安装未知应用」授权页，授权返回后 onResume 自动一键安装。
            phase = UpdatePhase.PERMISSION
            UpdateChecker.openInstallPermissionSettings(this)
        }
    }

    private fun openBrowser(url: String) {
        if (url.isBlank()) return
        runCatching {
            startActivity(
                Intent(Intent.ACTION_VIEW, Uri.parse(url))
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
            )
        }
    }
}

/** 将「标签 + 值」拼成一行文案：字符串带格式化占位符时用 String.format，否则追加值。 */
private fun formatWithValue(raw: String, value: String): String {
    if (!raw.contains("%")) return if (raw.isBlank()) value else "$raw $value"
    return runCatching { String.format(Locale.getDefault(), raw, value) }
        .getOrDefault("$raw $value")
}

/** 去掉文案末尾的格式占位符（无详情可填时使用）。 */
private fun stripPlaceholder(raw: String): String =
    raw.replace("%1\$s", "").replace("%1\$d", "").replace("%%", "%").trim().trimEnd('：', ':', ' ').trim()

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun UpdateScreen(
    currentVersion: String,
    phase: UpdatePhase,
    info: UpdateInfo?,
    progress: Int,
    errorDetail: String?,
    downloadError: Boolean,
    autoCheck: Boolean,
    onToggleAutoCheck: (Boolean) -> Unit,
    onCheck: () -> Unit,
    onRetry: () -> Unit,
    onDownload: (UpdateInfo) -> Unit,
    onInstall: () -> Unit,
    onGrantPermission: () -> Unit,
    onOpenBrowser: (String) -> Unit,
    onNavigateBack: () -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()

    Scaffold(
        modifier = Modifier
            .fillMaxSize()
            .nestedScroll(scrollBehavior.nestedScrollConnection),
        containerColor = MaterialTheme.colorScheme.surface,
        topBar = {
            LargeTopAppBar(
                title = {
                    Text(
                        text = stringResource(R.string.update_title),
                        fontWeight = FontWeight.SemiBold,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onNavigateBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Rounded.ArrowBack,
                            contentDescription = stringResource(R.string.settings_back),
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
        LazyColumn(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 12.dp),
            verticalArrangement = Arrangement.spacedBy(18.dp),
        ) {
            // 当前版本 Tonal 卡片
            item {
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.primaryContainer,
                        contentColor = MaterialTheme.colorScheme.onPrimaryContainer,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(18.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Icon(
                            imageVector = Icons.Rounded.SystemUpdate,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onPrimaryContainer,
                        )
                        Spacer(Modifier.width(14.dp))
                        Column(Modifier.weight(1f)) {
                            Text(
                                text = formatWithValue(
                                    stringResource(R.string.update_current_version),
                                    "v$currentVersion",
                                ),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Spacer(Modifier.height(2.dp))
                            Text(
                                text = stringResource(R.string.app_name),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onPrimaryContainer.copy(alpha = 0.8f),
                            )
                        }
                    }
                }
            }

            // 状态区（检查中 / 已是最新 / 有新版本 / 下载中 / 已下载 / 需授权 / 失败）
            item {
                when (phase) {
                    UpdatePhase.CHECKING -> CheckingCard()

                    UpdatePhase.UP_TO_DATE -> UpToDateCard()

                    UpdatePhase.ERROR -> ErrorCard(
                        downloadError = downloadError,
                        detail = errorDetail,
                        onRetry = onRetry,
                    )

                    else -> {
                        val target = info
                        if (target != null) {
                            Column(verticalArrangement = Arrangement.spacedBy(18.dp)) {
                                ReleaseInfoCard(target)
                                if (target.notes.isNotBlank()) {
                                    ReleaseNotesCard(target.notes)
                                }
                                when (phase) {
                                    UpdatePhase.AVAILABLE -> Button(
                                        onClick = { onDownload(target) },
                                        shape = RoundedCornerShape(18.dp),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Icon(Icons.Rounded.Download, contentDescription = null)
                                        Spacer(Modifier.width(8.dp))
                                        Text(stringResource(R.string.update_download_install))
                                    }

                                    UpdatePhase.DOWNLOADING -> DownloadingCard(progress)

                                    UpdatePhase.DOWNLOADED -> Button(
                                        onClick = onInstall,
                                        shape = RoundedCornerShape(18.dp),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Icon(Icons.Rounded.SystemUpdate, contentDescription = null)
                                        Spacer(Modifier.width(8.dp))
                                        Text(stringResource(R.string.update_install_now))
                                    }

                                    UpdatePhase.PERMISSION -> PermissionCard(onGrantPermission)

                                    else -> Unit
                                }
                            }
                        }
                    }
                }
            }

            // 自动检查更新开关
            item {
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    ListItem(
                        leadingContent = {
                            Icon(
                                imageVector = Icons.Rounded.Autorenew,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                            )
                        },
                        headlineContent = {
                            Text(
                                text = stringResource(R.string.update_auto_check_title),
                                fontWeight = FontWeight.Medium,
                            )
                        },
                        supportingContent = {
                            Text(text = stringResource(R.string.update_auto_check_desc))
                        },
                        trailingContent = {
                            Switch(
                                checked = autoCheck,
                                onCheckedChange = { checked -> onToggleAutoCheck(checked) },
                            )
                        },
                        colors = ListItemDefaults.colors(containerColor = Color.Transparent),
                    )
                }
            }

            // 浏览器打开发布页（有新版本信息时展示）
            val target = info
            if (target != null && target.htmlUrl.isNotBlank()) {
                item {
                    Box(modifier = Modifier.fillMaxWidth(), contentAlignment = Alignment.Center) {
                        TextButton(onClick = { onOpenBrowser(target.htmlUrl) }) {
                            Icon(
                                imageVector = Icons.Rounded.OpenInNew,
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.update_open_in_browser))
                        }
                    }
                }
            }

            item { Spacer(Modifier.height(12.dp)) }
        }
    }
}

@Composable
private fun CheckingCard() {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(24.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.Center,
        ) {
            CircularProgressIndicator(
                modifier = Modifier.size(28.dp),
                strokeWidth = 3.dp,
            )
            Spacer(Modifier.width(16.dp))
            Text(
                text = stringResource(R.string.update_checking),
                style = MaterialTheme.typography.bodyLarge,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun UpToDateCard() {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.primaryContainer,
            contentColor = MaterialTheme.colorScheme.onPrimaryContainer,
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(24.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Icon(
                imageVector = Icons.Rounded.CheckCircle,
                contentDescription = null,
                modifier = Modifier.size(36.dp),
                tint = MaterialTheme.colorScheme.onPrimaryContainer,
            )
            Text(
                text = stringResource(R.string.update_up_to_date),
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
        }
    }
}

@Composable
private fun ReleaseInfoCard(target: UpdateInfo) {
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
            Row(verticalAlignment = Alignment.CenterVertically) {
                Surface(
                    shape = CircleShape,
                    color = MaterialTheme.colorScheme.secondaryContainer,
                    contentColor = MaterialTheme.colorScheme.onSecondaryContainer,
                    modifier = Modifier.size(44.dp),
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        Icon(
                            imageVector = Icons.Rounded.SystemUpdate,
                            contentDescription = null,
                        )
                    }
                }
                Spacer(Modifier.width(14.dp))
                Column(Modifier.weight(1f)) {
                    Text(
                        text = stringResource(R.string.update_found),
                        style = MaterialTheme.typography.titleLarge,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = formatWithValue(
                            stringResource(R.string.update_latest_version),
                            "v${target.version}",
                        ),
                        style = MaterialTheme.typography.labelLarge,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
            }
        }
    }
}

@Composable
private fun ReleaseNotesCard(notes: String) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                text = stringResource(R.string.update_release_notes),
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            Text(
                text = notes,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun DownloadingCard(progress: Int) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Text(
                text = formatWithValue(
                    stringResource(R.string.update_downloading),
                    "${progress.coerceIn(0, 100)}%",
                ),
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            LinearProgressIndicator(
                progress = { progress.coerceIn(0, 100) / 100f },
                modifier = Modifier
                    .fillMaxWidth()
                    .height(8.dp),
                color = MaterialTheme.colorScheme.primary,
                trackColor = MaterialTheme.colorScheme.surfaceContainerHighest,
                strokeCap = StrokeCap.Round,
            )
        }
    }
}

@Composable
private fun PermissionCard(onGrantPermission: () -> Unit) {
    Card(
        shape = RoundedCornerShape(28.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.tertiaryContainer,
            contentColor = MaterialTheme.colorScheme.onTertiaryContainer,
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(
                    imageVector = Icons.Rounded.WarningAmber,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onTertiaryContainer,
                )
                Spacer(Modifier.width(10.dp))
                Text(
                    text = stringResource(R.string.update_permission_title),
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                )
            }
            Text(
                text = stringResource(R.string.update_permission_desc),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onTertiaryContainer.copy(alpha = 0.9f),
            )
            FilledTonalButton(
                onClick = onGrantPermission,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.SystemUpdate, contentDescription = null)
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.update_grant_permission))
            }
        }
    }
}

@Composable
private fun ErrorCard(
    downloadError: Boolean,
    detail: String?,
    onRetry: () -> Unit,
) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.errorContainer,
            contentColor = MaterialTheme.colorScheme.onErrorContainer,
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(
                    imageVector = Icons.Rounded.ErrorOutline,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onErrorContainer,
                )
                Spacer(Modifier.width(10.dp))
                val rawTitle = stringResource(
                    if (downloadError) R.string.update_download_failed else R.string.update_check_failed,
                )
                Text(
                    text = if (!detail.isNullOrBlank()) {
                        formatWithValue(rawTitle, detail.orEmpty())
                    } else {
                        stripPlaceholder(rawTitle)
                    },
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                )
            }
            FilledTonalButton(
                onClick = onRetry,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Rounded.Refresh, contentDescription = null)
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.update_check_btn))
            }
        }
    }
}