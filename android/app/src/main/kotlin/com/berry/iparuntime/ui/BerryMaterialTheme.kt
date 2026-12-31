package com.berry.iparuntime.ui

import android.os.Build
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp

// 兜底 M3 5 级 Tonal Surface 色板（Android 12+ 优先启用系统 Monet 动态取色）
private val FallbackLight = lightColorScheme(
    primary = Color(0xFF4750C8),
    onPrimary = Color.White,
    primaryContainer = Color(0xFFE0E2FF),
    onPrimaryContainer = Color(0xFF0A1063),
    secondary = Color(0xFFB73D66),
    secondaryContainer = Color(0xFFFFD9E3),
    tertiary = Color(0xFF006780),
    tertiaryContainer = Color(0xFFB8EAFF),
    background = Color(0xFFFBF8FD),
    surface = Color(0xFFFBF8FD),
    surfaceContainerLowest = Color.White,
    surfaceContainerLow = Color(0xFFF5F2F9),
    surfaceContainer = Color(0xFFEFECF4),
    surfaceContainerHigh = Color(0xFFE9E6EE),
    surfaceContainerHighest = Color(0xFFE3E0E8),
)

private val FallbackDark = darkColorScheme(
    primary = Color(0xFFBEC2FF),
    onPrimary = Color(0xFF171E82),
    primaryContainer = Color(0xFF2F379E),
    onPrimaryContainer = Color(0xFFE0E2FF),
    secondary = Color(0xFFFFB0C8),
    secondaryContainer = Color(0xFF7B1C42),
    tertiary = Color(0xFF78D2F2),
    background = Color(0xFF121318),
    surface = Color(0xFF121318),
    surfaceContainerLowest = Color(0xFF0D0E13),
    surfaceContainerLow = Color(0xFF1A1B21),
    surfaceContainer = Color(0xFF1E1F25),
    surfaceContainerHigh = Color(0xFF282930),
    surfaceContainerHighest = Color(0xFF33343B),
)

private val ExpressiveShapes = Shapes(
    extraSmall = RoundedCornerShape(10.dp),
    small = RoundedCornerShape(14.dp),
    medium = RoundedCornerShape(20.dp),
    large = RoundedCornerShape(24.dp),
    extraLarge = RoundedCornerShape(28.dp),
)

@Composable
fun BerryMaterialTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    dynamicColor: Boolean = true,
    content: @Composable () -> Unit,
) {
    val context = LocalContext.current
    val scheme = when {
        dynamicColor && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S ->
            if (darkTheme) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
        darkTheme -> FallbackDark
        else -> FallbackLight
    }
    MaterialTheme(
        colorScheme = scheme,
        shapes = ExpressiveShapes,
        content = content,
    )
}
