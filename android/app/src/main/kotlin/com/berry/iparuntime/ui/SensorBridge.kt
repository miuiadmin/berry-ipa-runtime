package com.berry.iparuntime.ui

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager

/**
 * 极薄 Android SensorManager -> C++20 CoreMotion 硬件传感器转发桥。
 * 仅负责注册/注销加速度计与陀螺仪并转换重力单位，不在 Kotlin 层包含任何 iOS 运行时逻辑。
 */
class SensorBridge(
    context: Context,
    private val onMotion: (Float, Float, Float, Float, Float, Float) -> Unit,
) : SensorEventListener {

    private companion object {
        private const val APPLE_COREMOTION_GRAVITY_DIVISOR = -9.80665f
    }

    private val sensorManager: SensorManager? = runCatching {
        val appContext = context.applicationContext ?: context
        appContext.getSystemService(Context.SENSOR_SERVICE) as? SensorManager
    }.getOrNull()

    private val accelerometer: Sensor? = runCatching {
        sensorManager?.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)
    }.getOrNull()

    private val gyroscope: Sensor? = runCatching {
        sensorManager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
    }.getOrNull()

    @Volatile
    private var started: Boolean = false

    @Volatile
    private var ax: Float = 0f

    @Volatile
    private var ay: Float = 0f

    @Volatile
    private var az: Float = 0f

    @Volatile
    private var gx: Float = 0f

    @Volatile
    private var gy: Float = 0f

    @Volatile
    private var gz: Float = 0f

    fun start() {
        val manager = sensorManager ?: return
        if (started) return

        started = true
        var registeredAny = false
        accelerometer?.let { sensor ->
            val ok = runCatching {
                manager.registerListener(this, sensor, SensorManager.SENSOR_DELAY_GAME)
            }.getOrDefault(false)
            if (ok) registeredAny = true
        }
        gyroscope?.let { sensor ->
            val ok = runCatching {
                manager.registerListener(this, sensor, SensorManager.SENSOR_DELAY_GAME)
            }.getOrDefault(false)
            if (ok) registeredAny = true
        }
        if (!registeredAny) {
            started = false
        }
    }

    fun stop() {
        if (!started) return
        started = false
        runCatching {
            sensorManager?.unregisterListener(this)
        }
    }

    override fun onSensorChanged(event: SensorEvent?) {
        if (!started) return
        val values = event?.values ?: return
        if (values.size < 3) return

        when (event.sensor?.type) {
            Sensor.TYPE_ACCELEROMETER -> {
                ax = values[0] / APPLE_COREMOTION_GRAVITY_DIVISOR
                ay = values[1] / APPLE_COREMOTION_GRAVITY_DIVISOR
                az = values[2] / APPLE_COREMOTION_GRAVITY_DIVISOR
                onMotion(ax, ay, az, gx, gy, gz)
            }
            Sensor.TYPE_GYROSCOPE -> {
                gx = values[0]
                gy = values[1]
                gz = values[2]
                onMotion(ax, ay, az, gx, gy, gz)
            }
            else -> Unit
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
}
