package com.berry.iparuntime

import android.app.Application

/**
 * 应用入口 Application：在进程启动的第一时间接入 Diagnostics（崩溃捕获 / 会话状态 / 日志）。
 * 保持极薄，不在此处包装 base context（语言包装由各 Activity 自行完成）。
 */
class BerryApp : Application() {
    override fun onCreate() {
        super.onCreate()
        Diagnostics.init(this)
    }
}
