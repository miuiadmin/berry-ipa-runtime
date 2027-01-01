package com.berry.iparuntime.ui

import android.content.Context
import android.content.res.Configuration
import java.util.Locale

/**
 * 应用内语言管理器：默认简体中文（zh-CN），支持一键切换 简体中文 / 繁體中文 / English。
 */
object AppLocaleHelper {
    private const val PREFS = "berry_ipa_prefs"
    private const val KEY_LANG = "app_language"
    private const val KEY_STUB_MISSING = "stub_missing"

    const val LANG_ZH_CN = "zh-CN"
    const val LANG_ZH_TW = "zh-TW"
    const val LANG_EN = "en"

    fun getLanguage(context: Context): String {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        return prefs.getString(KEY_LANG, LANG_ZH_CN) ?: LANG_ZH_CN
    }

    fun setLanguage(context: Context, tag: String) {
        val normalized = when (tag) {
            LANG_ZH_TW, LANG_EN -> tag
            else -> LANG_ZH_CN
        }
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_LANG, normalized)
            .apply()
    }

    fun getStubMissing(context: Context): Boolean =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getBoolean(KEY_STUB_MISSING, false)

    fun setStubMissing(context: Context, enabled: Boolean) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(KEY_STUB_MISSING, enabled)
            .apply()
    }

    fun wrapContext(base: Context): Context {
        val locale = when (getLanguage(base)) {
            LANG_ZH_TW -> Locale.TRADITIONAL_CHINESE
            LANG_EN -> Locale.ENGLISH
            else -> Locale.SIMPLIFIED_CHINESE
        }
        Locale.setDefault(locale)
        val config = Configuration(base.resources.configuration)
        config.setLocale(locale)
        return base.createConfigurationContext(config)
    }
}
