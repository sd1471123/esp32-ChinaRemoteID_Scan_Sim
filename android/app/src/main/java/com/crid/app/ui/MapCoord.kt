package com.crid.app.ui

import com.amap.api.maps.model.LatLng
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.sin
import kotlin.math.sqrt

/**
 * 设备配置、RID 广播与日志坐标始终是 WGS-84；高德国内底图用 GCJ-02。
 * 只在把坐标喂给高德 SDK 显示时做正向纠偏，数据层不存纠偏后的值。
 */
internal object MapCoord {
    private const val PI = 3.1415926535897932384626
    private const val AXIS = 6378245.0
    private const val EE = 0.00669342162296594323

    fun amap(lat: Double, lon: Double): LatLng {
        if (lat == 0.0 && lon == 0.0) return LatLng(0.0, 0.0)
        if (lon <= 73.66 || lon >= 135.05 || lat <= 3.86 || lat >= 53.55) {
            return LatLng(lat, lon)
        }
        var dLat = transformLat(lon - 105.0, lat - 35.0)
        var dLon = transformLon(lon - 105.0, lat - 35.0)
        val radLat = lat / 180.0 * PI
        var magic = sin(radLat)
        magic = 1 - EE * magic * magic
        val sqrtMagic = sqrt(magic)
        dLat = dLat * 180.0 / (AXIS * (1 - EE) / (magic * sqrtMagic) * PI)
        dLon = dLon * 180.0 / (AXIS / sqrtMagic * cos(radLat) * PI)
        return LatLng(lat + dLat, lon + dLon)
    }

    private fun transformLat(x: Double, y: Double): Double {
        var r = -100.0 + 2.0 * x + 3.0 * y + 0.2 * y * y + 0.1 * x * y
        r += 0.2 * sqrt(abs(x))
        r += (20.0 * sin(6.0 * x * PI) + 20.0 * sin(2.0 * x * PI)) * 2.0 / 3.0
        r += (20.0 * sin(y * PI) + 40.0 * sin(y / 3.0 * PI)) * 2.0 / 3.0
        r += (160.0 * sin(y / 12.0 * PI) + 320.0 * sin(y * PI / 30.0)) * 2.0 / 3.0
        return r
    }

    private fun transformLon(x: Double, y: Double): Double {
        var r = 300.0 + x + 2.0 * y + 0.1 * x * x + 0.1 * x * y
        r += 0.1 * sqrt(abs(x))
        r += (20.0 * sin(6.0 * x * PI) + 20.0 * sin(2.0 * x * PI)) * 2.0 / 3.0
        r += (20.0 * sin(x * PI) + 40.0 * sin(x / 3.0 * PI)) * 2.0 / 3.0
        r += (150.0 * sin(x / 12.0 * PI) + 300.0 * sin(x / 30.0 * PI)) * 2.0 / 3.0
        return r
    }
}
