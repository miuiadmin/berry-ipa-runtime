package com.berry.iparuntime

import android.content.Context
import android.content.Intent
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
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
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowBack
import androidx.compose.material.icons.rounded.BugReport
import androidx.compose.material.icons.rounded.GraphicEq
import androidx.compose.material.icons.rounded.Language
import androidx.compose.material.icons.rounded.Memory
import androidx.compose.material.icons.rounded.Storage
import androidx.compose.material.icons.rounded.SystemUpdate
import androidx.compose.material.icons.rounded.Tune
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LargeTopAppBar
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SegmentedButton
import androidx.compose.material3.SegmentedButtonDefaults
import androidx.compose.material3.SingleChoiceSegmentedButtonRow
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.ui.AppLocaleHelper
import com.berry.iparuntime.ui.BerryMaterialTheme

/**
 * 全屏 Material Design 3 Expressive 设置页（非悬浮抽屉）：
 * - 默认简体中文，支持实时切换 简体中文 / 繁體中文 / English；
 * - 展示 C++20 iOS Wine 运行时状态、Wine 缺失符号诊断桩开关、软件更新与 Berry 3 同款品牌标识。
 * - 不导入任何 iOS 固件 / IPSW / dyld_shared_cache（与 Wine 不导入 Windows 固件同理）。
 */
class SettingsActivity : ComponentActivity() {
    companion object {
        const val EXTRA_SPACE_ID = "space_id"
    }

    private var diagStatusKind by mutableStateOf("")

    private fun currentDiagKind(): String =
        runCatching { Diagnostics.currentStatus(this).kind }.getOrDefault("")

    override fun onResume() {
        super.onResume()
        diagStatusKind = currentDiagKind()
    }

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocaleHelper.wrapContext(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        val coreVersion = if (BirNative.loaded) BirNative.version() else "0.1.1-beta.5"
        val gpuName = if (BirNative.loaded) {
            runCatching { BirNative.gpuName() }.getOrDefault("Vulkan / Clean-room")
        } else {
            "Vulkan / Clean-room"
        }
        val currentLang = AppLocaleHelper.getLanguage(this)
        val initialStub = AppLocaleHelper.getStubMissing(this)
        val appVersion = UpdateChecker.currentVersion(this)
        val initialAutoCheck = UpdateChecker.isAutoCheckEnabled(this)
        diagStatusKind = currentDiagKind()

        setContent {
            BerryMaterialTheme {
                FullScreenSettings(
                    coreVersion = coreVersion,
                    gpuName = gpuName,
                    appVersion = appVersion,
                    currentLanguage = currentLang,
                    initialStubMissing = initialStub,
                    initialAutoCheck = initialAutoCheck,
                    diagStatusKind = diagStatusKind,
                    onOpenDiagnostics = {
                        startActivity(Intent(this, DiagnosticsActivity::class.java))
                    },
                    onSelectLanguage = { tag ->
                        if (tag != AppLocaleHelper.getLanguage(this)) {
                            AppLocaleHelper.setLanguage(this, tag)
                            setResult(RESULT_OK)
                            recreate()
                        }
                    },
                    onToggleStubMissing = { enabled ->
                        AppLocaleHelper.setStubMissing(this, enabled)
                        if (BirNative.loaded) BirNative.setStubMissing(enabled)
                    },
                    onToggleAutoCheck = { enabled ->
                        UpdateChecker.setAutoCheckEnabled(this, enabled)
                    },
                    onOpenUpdate = {
                        startActivity(Intent(this, UpdateActivity::class.java))
                    },
                    onNavigateBack = { finish() },
                )
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun FullScreenSettings(
    coreVersion: String,
    gpuName: String,
    appVersion: String,
    currentLanguage: String,
    initialStubMissing: Boolean,
    initialAutoCheck: Boolean,
    diagStatusKind: String,
    onOpenDiagnostics: () -> Unit,
    onSelectLanguage: (String) -> Unit,
    onToggleStubMissing: (Boolean) -> Unit,
    onToggleAutoCheck: (Boolean) -> Unit,
    onOpenUpdate: () -> Unit,
    onNavigateBack: () -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()
    var stubMissing by remember { mutableStateOf(initialStubMissing) }
    var autoCheck by remember { mutableStateOf(initialAutoCheck) }

    val langOptions = listOf(
        AppLocaleHelper.LANG_ZH_CN to stringResource(R.string.lang_zh_cn),
        AppLocaleHelper.LANG_ZH_TW to stringResource(R.string.lang_zh_tw),
        AppLocaleHelper.LANG_EN to stringResource(R.string.lang_en),
    )

    Scaffold(
        modifier = Modifier
            .fillMaxSize()
            .nestedScroll(scrollBehavior.nestedScrollConnection),
        containerColor = MaterialTheme.colorScheme.surface,
        topBar = {
            LargeTopAppBar(
                title = {
                    Text(
                        text = stringResource(R.string.settings_title),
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
            // 分组 1：语言与显示（默认简体中文，一键切换）
            item {
                SectionHeader(stringResource(R.string.section_language))
                Spacer(Modifier.height(8.dp))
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
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Icon(
                                imageVector = Icons.Rounded.Language,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                            )
                            Spacer(Modifier.width(12.dp))
                            Column {
                                Text(
                                    text = stringResource(R.string.language_label),
                                    style = MaterialTheme.typography.titleMedium,
                                    fontWeight = FontWeight.SemiBold,
                                )
                                Text(
                                    text = stringResource(R.string.language_desc),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                        SingleChoiceSegmentedButtonRow(modifier = Modifier.fillMaxWidth()) {
                            langOptions.forEachIndexed { index, (tag, label) ->
                                SegmentedButton(
                                    selected = currentLanguage == tag,
                                    onClick = { onSelectLanguage(tag) },
                                    shape = SegmentedButtonDefaults.itemShape(
                                        index = index,
                                        count = langOptions.size,
                                    ),
                                ) {
                                    Text(label, maxLines = 1)
                                }
                            }
                        }
                    }
                }
            }

            // 分组 2：iOS Wine 运行时诊断
            item {
                SectionHeader(stringResource(R.string.section_runtime))
                Spacer(Modifier.height(8.dp))
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(modifier = Modifier.fillMaxWidth()) {
                        RuntimeRow(Icons.Rounded.Memory, stringResource(R.string.engine_core_label), coreVersion)
                        HorizontalDivider(modifier = Modifier.padding(horizontal = 16.dp), color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                        RuntimeRow(Icons.Rounded.Tune, stringResource(R.string.gpu_backend_label), gpuName)
                        HorizontalDivider(modifier = Modifier.padding(horizontal = 16.dp), color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                        RuntimeRow(Icons.Rounded.Memory, stringResource(R.string.arch_label), stringResource(R.string.arch_value))
                        HorizontalDivider(modifier = Modifier.padding(horizontal = 16.dp), color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                        RuntimeRow(Icons.Rounded.GraphicEq, stringResource(R.string.audio_label), stringResource(R.string.audio_value))
                        HorizontalDivider(modifier = Modifier.padding(horizontal = 16.dp), color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.45f))
                        RuntimeRow(Icons.Rounded.Storage, stringResource(R.string.db_label), stringResource(R.string.db_value))
                    }
                }
            }

            // 分组 3：兼容性（Wine 缺失符号诊断桩）
            item {
                SectionHeader(stringResource(R.string.section_compat))
                Spacer(Modifier.height(8.dp))
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(bottom = 4.dp),
                    ) {
                        ListItem(
                            leadingContent = {
                                Icon(
                                    imageVector = Icons.Rounded.BugReport,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.primary,
                                )
                            },
                            headlineContent = {
                                Text(
                                    text = stringResource(R.string.stub_mode_title),
                                    fontWeight = FontWeight.Medium,
                                )
                            },
                            supportingContent = {
                                Text(text = stringResource(R.string.stub_mode_desc))
                            },
                            trailingContent = {
                                Switch(
                                    checked = stubMissing,
                                    onCheckedChange = { checked ->
                                        stubMissing = checked
                                        onToggleStubMissing(checked)
                                    },
                                )
                            },
                            colors = ListItemDefaults.colors(containerColor = Color.Transparent),
                        )
                    }
                }
            }

            // 分组 4：软件更新（应用版本 / 自动检查更新 / 进入全屏更新页）
            item {
                SectionHeader(stringResource(R.string.section_update))
                Spacer(Modifier.height(8.dp))
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(modifier = Modifier.fillMaxWidth()) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(18.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Icon(
                                imageVector = Icons.Rounded.SystemUpdate,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                            )
                            Spacer(Modifier.width(12.dp))
                            Column(Modifier.weight(1f)) {
                                Text(
                                    text = updateLabelWithValue(
                                        stringResource(R.string.update_current_version),
                                        "v$appVersion",
                                    ),
                                    style = MaterialTheme.typography.titleMedium,
                                    fontWeight = FontWeight.SemiBold,
                                )
                                Text(
                                    text = stringResource(R.string.update_settings_desc),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                        ListItem(
                            leadingContent = {
                                Icon(
                                    imageVector = Icons.Rounded.SystemUpdate,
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
                                    onCheckedChange = { checked ->
                                        autoCheck = checked
                                        onToggleAutoCheck(checked)
                                    },
                                )
                            },
                            colors = ListItemDefaults.colors(containerColor = Color.Transparent),
                        )
                        FilledTonalButton(
                            onClick = onOpenUpdate,
                            shape = RoundedCornerShape(18.dp),
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 16.dp, vertical = 4.dp),
                        ) {
                            Icon(Icons.Rounded.SystemUpdate, contentDescription = null)
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.update_check_btn))
                        }
                    }
                }
            }

            // 分组 5：诊断与反馈
            item {
                val diagStatusLine = when (diagStatusKind) {
                    "ok" -> stringResource(R.string.diag_status_ok)
                    "failed" -> stringResource(R.string.diag_status_failed)
                    "native_crash", "java_crash", "unclean" -> stringResource(R.string.diag_status_crashed)
                    else -> stringResource(R.string.diag_status_unknown)
                }
                SectionHeader(stringResource(R.string.section_diag))
                Spacer(Modifier.height(8.dp))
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
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Icon(
                                imageVector = Icons.Rounded.BugReport,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                            )
                            Spacer(Modifier.width(12.dp))
                            Column {
                                Text(
                                    text = stringResource(R.string.diag_title),
                                    style = MaterialTheme.typography.titleMedium,
                                    fontWeight = FontWeight.SemiBold,
                                )
                                Text(
                                    text = stringResource(R.string.diag_settings_desc),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                        Text(
                            text = diagStatusLine,
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        FilledTonalButton(
                            onClick = onOpenDiagnostics,
                            shape = RoundedCornerShape(18.dp),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Icon(Icons.Rounded.BugReport, contentDescription = null)
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.diag_open))
                        }
                    }
                }
            }

            // 分组 6：关于（使用 Berry 3 浏览器同款纯白底深蓝线稿莓果图标）
            item {
                SectionHeader(stringResource(R.string.section_about))
                Spacer(Modifier.height(8.dp))
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(18.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Surface(
                            shape = RoundedCornerShape(16.dp),
                            color = Color.White,
                            tonalElevation = 1.dp,
                            modifier = Modifier.size(56.dp),
                        ) {
                            Box(
                                contentAlignment = Alignment.Center,
                                modifier = Modifier
                                    .fillMaxSize()
                                    .clip(RoundedCornerShape(16.dp))
                                    .background(Color.White)
                                    .padding(6.dp),
                            ) {
                                Image(
                                    painter = painterResource(R.drawable.ic_berry_mark),
                                    contentDescription = stringResource(R.string.app_name),
                                    modifier = Modifier.fillMaxSize(),
                                )
                            }
                        }
                        Spacer(Modifier.width(16.dp))
                        Column(Modifier.weight(1f)) {
                            Text(
                                text = stringResource(R.string.app_name),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = "v$coreVersion",
                                style = MaterialTheme.typography.labelMedium,
                                color = MaterialTheme.colorScheme.primary,
                            )
                            Spacer(Modifier.height(4.dp))
                            Text(
                                text = stringResource(R.string.about_desc),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                }
                Spacer(Modifier.height(24.dp))
            }
        }
    }
}

@Composable
private fun SectionHeader(title: String) {
    Text(
        text = title,
        style = MaterialTheme.typography.labelLarge,
        fontWeight = FontWeight.SemiBold,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(horizontal = 6.dp),
    )
}

@Composable
private fun RuntimeRow(icon: ImageVector, title: String, value: String) {
    ListItem(
        leadingContent = {
            Icon(
                imageVector = icon,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        },
        headlineContent = { Text(title, style = MaterialTheme.typography.bodyMedium) },
        supportingContent = {
            Text(
                text = value,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        },
        colors = ListItemDefaults.colors(containerColor = Color.Transparent),
    )
}

/** 将「标签 + 值」拼成一行文案：字符串带格式化占位符时用 String.format，否则追加值。 */
private fun updateLabelWithValue(raw: String, value: String): String {
    if (!raw.contains("%")) return if (raw.isBlank()) value else "$raw $value"
    return runCatching { String.format(java.util.Locale.getDefault(), raw, value) }
        .getOrDefault("$raw $value")
}
