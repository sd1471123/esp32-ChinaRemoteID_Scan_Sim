package com.crid.app.ui

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import com.amap.api.maps.CameraUpdateFactory
import com.amap.api.maps.model.LatLngBounds
import com.amap.api.maps.MapView
import com.amap.api.maps.model.BitmapDescriptor
import com.amap.api.maps.model.BitmapDescriptorFactory
import com.amap.api.maps.model.LatLng
import com.amap.api.maps.model.MarkerOptions
import com.crid.app.R
import com.crid.app.data.Track
import com.crid.app.data.UiState
import com.crid.app.ui.theme.CridGreen
import com.crid.app.ui.theme.CridGrey
import com.crid.app.ui.theme.CridOrange

@Composable
fun MapScreen(state: UiState) {
    val tracks = state.rx?.tracks.orEmpty()
    val selfLat = state.selfLat
    val selfLon = state.selfLon
    var fitTick by remember { mutableIntStateOf(0) }

    BoxWithConstraints(Modifier.fillMaxSize()) {
        val compact = maxWidth < 400.dp
        LiveMap(
            tracks = tracks,
            fitTick = fitTick,
            selfLat = selfLat,
            selfLon = selfLon,
            onFitConsumed = { fitTick = 0 },
            modifier = Modifier.fillMaxSize(),
        )

        Button(
            onClick = { fitTick++ },
            modifier = Modifier
                .align(Alignment.TopEnd)
                .padding(10.dp),
            colors = ButtonDefaults.buttonColors(containerColor = Color.White, contentColor = CridGreen),
        ) { Text("全览", fontSize = 12.sp) }

        Row(
            modifier = Modifier
                .align(Alignment.BottomStart)
                .fillMaxWidth()
                .padding(10.dp)
                .background(Color(0xF2FFFFFF), RoundedCornerShape(8.dp))
                .padding(horizontal = 8.dp, vertical = 5.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Row(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                LegendDot(protocolColor(4), "GB46750")
                LegendDot(protocolColor(3), "GB42590")
                LegendDot(protocolColor(0), "ASTM")
                LegendDot(CridOrange, "飞手")
            }
            Row(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    if (compact) "${tracks.count { it.active }}/${tracks.size}"
                    else "在线 ${tracks.count { it.active }} / ${tracks.size}",
                    fontSize = 10.sp,
                    color = CridGrey,
                )
                if (state.channel == "none") {
                    Text(
                        if (compact) "未连接" else "未连接设备",
                        fontSize = 10.sp,
                        color = Color(0xFFC0392B),
                    )
                }
            }
        }
    }
}

@Composable
private fun LegendDot(color: Color, label: String) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        Box(
            Modifier
                .size(9.dp)
                .background(color, RoundedCornerShape(50))
        )
        Text(label, Modifier.padding(start = 4.dp), fontSize = 10.sp, color = CridGrey)
    }
}

@Composable
private fun LiveMap(
    tracks: List<Track>,
    fitTick: Int,
    selfLat: Double?,
    selfLon: Double?,
    onFitConsumed: () -> Unit,
    modifier: Modifier,
) {
    val context = LocalContext.current
    val mapView = remember {
        MapView(context).apply {
            onCreate(null)
            map.uiSettings.isZoomControlsEnabled = false
            map.moveCamera(CameraUpdateFactory.newLatLngZoom(LatLng(34.0, 108.0), 15f))
        }
    }

    val lifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            when (event) {
                Lifecycle.Event.ON_RESUME -> mapView.onResume()
                Lifecycle.Event.ON_PAUSE -> mapView.onPause()
                else -> Unit
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        // 进入地图页时 Activity 往往已是 RESUMED，Observer 收不到这次 ON_RESUME，
        // 必须补一次，否则高德底图瓦片不会开始加载
        if (lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) {
            mapView.onResume()
        }
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
            mapView.onDestroy()
        }
    }

    AndroidView(factory = { mapView }, modifier = modifier)

    // 自动全览与自身定位都只做一次：轮询每秒刷新目标列表，
    // 若每次都 moveCamera，用户拖动后的视角会被拉回。
    var autoFitDone by remember { mutableStateOf(false) }
    var selfCentered by remember { mutableStateOf(false) }
    LaunchedEffect(tracks, fitTick, selfLat, selfLon) {
        val map = mapView.map
        map.clear()
        val pts = mutableListOf<LatLng>()
        tracks.forEach { t ->
            if (t.hasPosition) {
                val p = MapCoord.amap(t.latitude, t.longitude)
                pts.add(p)
                // 无人机点按协议着色，与图例一致；离线目标灰显
                val dot = if (t.active) protocolColor(t.protocol) else Color(0xFF9CA3AF)
                map.addMarker(
                    MarkerOptions()
                        .position(p)
                        .title(t.displayName)
                        .snippet("${protocolName(t.protocol)} · ${t.rssi} dBm")
                        .icon(dotIcon(context, dot.toArgb()))
                )
            }
            if (t.has_op_loc && (t.op_latitude != 0.0 || t.op_longitude != 0.0)) {
                val p = MapCoord.amap(t.op_latitude, t.op_longitude)
                pts.add(p)
                map.addMarker(
                    MarkerOptions()
                        .position(p)
                        .title("飞手 " + t.displayName)
                        .icon(markerIcon(context, R.drawable.ic_marker_operator))
                )
            }
        }
        // 手机自身位置：蓝色标记，坐标同样只在显示层转 GCJ-02
        val selfPos = if (selfLat != null && selfLon != null && (selfLat != 0.0 || selfLon != 0.0)) {
            MapCoord.amap(selfLat, selfLon)
        } else {
            null
        }
        if (selfPos != null) {
            map.addMarker(
                MarkerOptions()
                    .position(selfPos)
                    .title("我的位置")
                    .snippet("手机 GPS（WGS-84，显示时转 GCJ-02）")
                    .icon(BitmapDescriptorFactory.defaultMarker(BitmapDescriptorFactory.HUE_AZURE))
            )
        }
        if (fitTick > 0) {
            // 用户点「全览」：无论当前有没有位置点都立即消费标志，
            // 避免目标晚到或数据短暂为空时下一帧又被拉回视角
            if (pts.isNotEmpty()) {
                val builder = LatLngBounds.Builder()
                pts.forEach { builder.include(it) }
                runCatching { map.moveCamera(CameraUpdateFactory.newLatLngBounds(builder.build(), 90)) }
            }
            autoFitDone = true
            onFitConsumed()
        } else if (pts.isNotEmpty() && !autoFitDone) {
            // 首次收到带位置的目标时自动全览一次，之后不再自动移动视角
            val builder = LatLngBounds.Builder()
            pts.forEach { builder.include(it) }
            runCatching { map.moveCamera(CameraUpdateFactory.newLatLngBounds(builder.build(), 90)) }
            autoFitDone = true
        } else if (pts.isEmpty() && selfPos != null && !selfCentered) {
            // 没有目标时只回到手机位置一次；之后允许自由拖动
            map.moveCamera(CameraUpdateFactory.newLatLngZoom(selfPos, 15f))
            selfCentered = true
        }
    }
}

internal fun markerIcon(context: Context, res: Int): BitmapDescriptor {
    val drawable = ContextCompat.getDrawable(context, res)
        ?: return BitmapDescriptorFactory.defaultMarker()
    val size = (26f * context.resources.displayMetrics.density).toInt().coerceAtLeast(1)
    val bitmap = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888)
    val canvas = Canvas(bitmap)
    drawable.setBounds(0, 0, size, size)
    drawable.draw(canvas)
    return BitmapDescriptorFactory.fromBitmap(bitmap)
}

/* 无人机点：协议色实心圆 + 白边，和网页地图的样式保持一致 */
internal fun dotIcon(context: Context, color: Int): BitmapDescriptor {
    val density = context.resources.displayMetrics.density
    val radius = 8f * density
    val size = (radius * 2f + 4f * density).toInt().coerceAtLeast(1)
    val bitmap = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888)
    val canvas = Canvas(bitmap)
    val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    val c = size / 2f
    paint.style = Paint.Style.FILL
    paint.color = color
    canvas.drawCircle(c, c, radius, paint)
    paint.style = Paint.Style.STROKE
    paint.strokeWidth = 2f * density
    paint.color = android.graphics.Color.WHITE
    canvas.drawCircle(c, c, radius, paint)
    return BitmapDescriptorFactory.fromBitmap(bitmap)
}
