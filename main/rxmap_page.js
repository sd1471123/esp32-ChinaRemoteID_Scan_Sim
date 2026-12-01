/* 接收端信号地图 —— 独立资源 /rxmap.js，按需加载
 *
 * 隔离原则（与发射端地图互不干扰的关键）：
 *   1. 只向 window 暴露一个对象 RXMAP（boot/update/resize/focus/
 *      replay/replayMark/replayEnd），不新增其它全局变量；
 *   2. 全部状态收在闭包内（m / lay / hist / autoFit），绝不使用发射端的地图变量与函数；
 *   3. 容器 id 为 rxmap / rxmapbox，与发射端的 map 完全不同；
 *   4. 不依赖页面的 q()/fld()/esc()，自带工具函数，页面出问题也不会牵连这里；
 *   5. 全部 ES5 语法 + 字符串拼接（不用模板串），最大化兼容性；
 *   6. 任何异常都在内部捕获，失败只降级为纯列表，绝不影响配置页与接收列表。
 *
 * 底图：高德 Web JS API（window.AMap）。设备热点无外网/脚本加载失败时
 * 自动改用 canvas 手绘网格，与旧版 Leaflet 时的行为一致。
 *
 * 坐标系：设备数据一律 WGS-84；只在喂给高德 API 前转成 GCJ-02，
 * 数据本身（hist / 后端 JSON / 弹窗显示）保持 WGS-84 不变。
 *
 * 航迹：按目标 mac 记录最近 200 个位置点，在线地图画折线、离线网格画折线；
 * 目标离线后以灰点+灰虚线航迹展示，后端清除航迹时同步清理。
 */
(function () {
  var AM = null;           // window.AMap 引用：boot 时取，避免声明同名变量遮蔽全局
  var m = null;            // 本模块自己的地图实例
  var lay = {};            // mac -> { d:无人机点, o:飞手点, line:连线, trail:航迹线, ring:焦点环, t:原始目标 }
  var hist = {};           // mac -> [[纬度,经度],...] 飞行航迹（WGS-84，最多 200 点）
  var autoFit = true;      // 是否自动缩放（用户手动拖动后置 false）
  var focusMac = null;     // 当前聚焦目标
  var infoWin = null;      // 高德信息窗，复用避免反复创建

  function q(id) { return document.getElementById(id); }

  function esc(s) {
    return String(s === null || s === undefined ? '' : s)
      .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
  }
  function f6(v) { return (v === null || v === undefined || isNaN(v)) ? '--' : Number(v).toFixed(6); }
  function f1(v) { return (v === null || v === undefined || isNaN(v)) ? '--' : Number(v).toFixed(1); }
  function protoName(p) { return p === 4 ? 'GB46750' : (p === 3 ? 'GB42590' : 'ASTM'); }
  function protoColor(p) { return p === 4 ? '#5b21b6' : (p === 3 ? '#0369a1' : '#6b7280'); }
  function noPos(t) { return !t || t.latitude === 0 && t.longitude === 0; }
  function noOp(t) { return !t || !t.has_op_loc || t.op_latitude === 0 && t.op_longitude === 0; }

  // ---- WGS-84 <-> GCJ-02 ----
  // 只在地图渲染层转换；hist / 后端 JSON / 弹窗显示的坐标始终是 WGS-84
  var PI = 3.1415926535897932384626, AXIS = 6378245.0, EE = 0.00669342162296594323;
  function outCN(lat, lon) {
    return !(lon > 73.66 && lon < 135.05 && lat > 3.86 && lat < 53.55);
  }
  function tLat(x, y) {
    var r = -100 + 2 * x + 3 * y + 0.2 * y * y + 0.1 * x * y + 0.2 * Math.sqrt(Math.abs(x));
    r += (20 * Math.sin(6 * x * PI) + 20 * Math.sin(2 * x * PI)) * 2 / 3;
    r += (20 * Math.sin(y * PI) + 40 * Math.sin(y / 3 * PI)) * 2 / 3;
    r += (160 * Math.sin(y / 12 * PI) + 320 * Math.sin(y * PI / 30)) * 2 / 3;
    return r;
  }
  function tLon(x, y) {
    var r = 300 + x + 2 * y + 0.1 * x * x + 0.1 * x * y + 0.1 * Math.sqrt(Math.abs(x));
    r += (20 * Math.sin(6 * x * PI) + 20 * Math.sin(2 * x * PI)) * 2 / 3;
    r += (20 * Math.sin(x * PI) + 40 * Math.sin(x / 3 * PI)) * 2 / 3;
    r += (150 * Math.sin(x / 12 * PI) + 300 * Math.sin(x / 30 * PI)) * 2 / 3;
    return r;
  }
  function w2g(lat, lon) {
    if (outCN(lat, lon)) return [lat, lon];
    var dLat = tLat(lon - 105, lat - 35), dLon = tLon(lon - 105, lat - 35);
    var rad = lat / 180 * PI, magic = Math.sin(rad);
    magic = 1 - EE * magic * magic;
    var sq = Math.sqrt(magic);
    dLat = dLat * 180 / (AXIS * (1 - EE) / (magic * sq) * PI);
    dLon = dLon * 180 / (AXIS / sq * Math.cos(rad) * PI);
    return [lat + dLat, lon + dLon];
  }
  function g2w(lat, lon) {
    if (outCN(lat, lon)) return [lat, lon];
    var wla = lat, wlo = lon;
    for (var i = 0; i < 3; i++) {
      var g = w2g(wla, wlo);
      wla += lat - g[0]; wlo += lon - g[1];
    }
    return [wla, wlo];
  }
  // 高德坐标顺序是 [经度, 纬度]
  function ampos(lat, lon) {
    var g = w2g(lat, lon);
    return [g[1], g[0]];
  }
  function boundsOf(pts) {
    var minLat = 1e9, maxLat = -1e9, minLng = 1e9, maxLng = -1e9;
    for (var i = 0; i < pts.length; i++) {
      var p = pts[i], la = p.lat, lo = p.lng;
      if (la < minLat) minLat = la;
      if (la > maxLat) maxLat = la;
      if (lo < minLng) minLng = lo;
      if (lo > maxLng) maxLng = lo;
    }
    return new AM.Bounds([minLng, minLat], [maxLng, maxLat]);
  }

  // ---- 飞行航迹 ----
  // 每个目标按 mac 记录最近 200 个位置点；网格与在线地图两种模式共用同一份数据
  var HIST_MAX = 200;

  function pushHist(mac, la, lo) {
    var h = hist[mac];
    if (!h) h = hist[mac] = [];
    var n = h.length;
    if (n) {
      var dla = la - h[n - 1][0], dlo = lo - h[n - 1][1];
      if (Math.abs(dla) < 1e-7 && Math.abs(dlo) < 1e-7) return;   // 位置未变
      if (Math.abs(dla) > 0.01 || Math.abs(dlo) > 0.01) {         // 疑似换机重识别，重新起线
        hist[mac] = [[la, lo]];
        return;
      }
    }
    h.push([la, lo]);
    if (h.length > HIST_MAX) h.shift();
  }

  // 航迹线样式：在线=协议色实线，离线=灰色虚线弱化
  function trailStyle(t) {
    return (t.active === false)
      ? { strokeColor: '#9ca3af', strokeWeight: 2, strokeOpacity: 0.4, strokeStyle: 'dashed' }
      : { strokeColor: protoColor(t.protocol), strokeWeight: 2, strokeOpacity: 0.6 };
  }

  function popHtml(t, drone) {
    if (drone) {
      return '<b>' + esc(t.uas_id || t.mac) + (t.active === false ? '（已离线）' : '') + '</b><br>'
        + protoName(t.protocol)
        + ' · ' + esc(t.drone_name || '') + '<br>' + f6(t.latitude) + ', ' + f6(t.longitude)
        + '<br>高度 ' + f1(t.altitude_geo) + ' m · RSSI ' + t.rssi + ' dBm';
    }
    return '<b>飞手位置 (遥控站)</b><br>' + esc(t.uas_id || t.mac) + '<br>'
      + f6(t.op_latitude) + ', ' + f6(t.op_longitude);
  }

  // 降级提示：仅在连 canvas 网格都不行时才隐藏地图容器并给一行说明
  function fail(msg) {
    try {
      mode = 'none';
      var box = q('rxmapbox');
      if (box) box.style.display = 'none';
      var n = q('rxmapfail');
      if (!n) {
        n = document.createElement('div');
        n.className = 'note';
        n.id = 'rxmapfail';
        var host = q('rxbox');
        if (host && q('rxlist')) host.insertBefore(n, q('rxlist'));
      }
      n.textContent = msg || '地图不可用，已降级为纯列表模式';
    } catch (e) { /* 降级过程自身出错则静默 */ }
  }

  function openInfo(pos, html) {
    try {
      if (!infoWin) infoWin = new AM.InfoWindow({ content: html, offset: new AM.Pixel(0, -12) });
      else infoWin.setContent(html);
      infoWin.open(m, pos);
    } catch (e) {}
  }

  // ---- 离线网格底图 ----
  // 设备热点没有互联网时高德脚本/瓦片取不到，此时改用 canvas 手绘网格：
  // 与发射端同款（米/像素比例尺 + 网格线），但范围自动贴合当前所有目标，
  // 因此即使完全离线也能看出无人机与飞手的相对方位和距离。
  var mode = 'none';      // map | grid | none
  var mpp = 20;           // 米/像素，会按目标范围自动收缩

  function gridCtx() {
    var cv = q('rxgrid');
    if (!cv || !cv.getContext) return null;
    return cv.getContext('2d');
  }

  // 依据所有目标经纬度（含历史航迹点）计算网格中心与米/像素
  function gridScale(tracks) {
    var i, t, n = 0, minLa = 1e9, maxLa = -1e9, minLo = 1e9, maxLo = -1e9;
    function eat(la, lo) {
      if (la === 0 && lo === 0) return;
      if (la < minLa) minLa = la;
      if (la > maxLa) maxLa = la;
      if (lo < minLo) minLo = lo;
      if (lo > maxLo) maxLo = lo;
      n++;
    }
    for (i = 0; i < tracks.length; i++) {
      t = tracks[i];
      eat(t.latitude, t.longitude);
      if (!noOp(t)) eat(t.op_latitude, t.op_longitude);
      var h = hist[t.mac];
      if (h) for (var j = 0; j < h.length; j++) eat(h[j][0], h[j][1]);
    }
    if (!n) return null;
    var cLa = (minLa + maxLa) / 2, cLo = (minLo + maxLo) / 2;
    // 经度方向的实际米数随纬度收缩
    var spanX = (maxLo - minLo) * 111320 * Math.cos(cLa * Math.PI / 180);
    var spanY = (maxLa - minLa) * 111320;
    var need = Math.max(spanX, spanY, 60) * 1.25 / 320;   // 留 25% 余量
    // 归整到 1/2/5 的整数档位，比例尺读数更规整
    var steps = [1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000];
    var v = steps[steps.length - 1];
    for (i = 0; i < steps.length; i++) {
      if (steps[i] >= need) { v = steps[i]; break; }
    }
    return { lat: cLa, lon: cLo, mpp: v };
  }

  // 把经纬度投影到网格像素坐标
  function gridXY(s, la, lo) {
    var dx = (lo - s.lon) * 111320 * Math.cos(s.lat * Math.PI / 180);
    var dy = (la - s.lat) * 111320;
    return [160 + dx / s.mpp, 160 - dy / s.mpp];
  }

  function drawRxGrid(tracks) {
    var x = gridCtx();
    if (!x) { fail('离线网格不可用，已降级为纯列表模式'); return; }
    var s = gridScale(tracks);
    var box = q('rxmapbox');
    var cv = q('rxgrid');
    var mapDiv = q('rxmap');
    if (box) box.style.display = 'block';
    if (mapDiv) mapDiv.style.display = 'none';
    if (cv) cv.style.display = 'block';
    var note = q('rxgridnote');
    if (note) {
      note.innerHTML = '<b>离线网格</b>（设备热点无互联网，地图底图不可用）'
        + '　比例尺 ' + (s ? s.mpp : 20) + ' 米/像素　网格间距 40 像素';
    }
    // 底
    x.fillStyle = '#fafafa';
    x.fillRect(0, 0, 320, 320);
    x.strokeStyle = '#e2e2e2';
    x.lineWidth = 1;
    for (var i = 0; i <= 320; i += 40) {
      x.beginPath(); x.moveTo(i, 0); x.lineTo(i, 320); x.stroke();
      x.beginPath(); x.moveTo(0, i); x.lineTo(320, i); x.stroke();
    }
    if (!s) {
      x.fillStyle = '#9ca3af';
      x.font = '12px sans-serif';
      x.fillText('暂无目标位置', 110, 164);
      return;
    }
    // 飞行航迹线：在线用协议色，离线用灰色
    for (i = 0; i < tracks.length; i++) {
      var t0 = tracks[i];
      var hh = hist[t0.mac];
      if (!hh || hh.length < 2) continue;
      x.beginPath();
      for (var j2 = 0; j2 < hh.length; j2++) {
        var hp = gridXY(s, hh[j2][0], hh[j2][1]);
        if (j2) x.lineTo(hp[0], hp[1]); else x.moveTo(hp[0], hp[1]);
      }
      x.lineWidth = 1.5;
      if (t0.active === false) {
        x.strokeStyle = '#c3c9d1';
      } else {
        x.globalAlpha = 0.55;
        x.strokeStyle = protoColor(t0.protocol);
      }
      x.stroke();
      x.globalAlpha = 1;
    }
    // 无人机点（离线目标灰点）
    for (i = 0; i < tracks.length; i++) {
      var t = tracks[i];
      if (noPos(t)) continue;
      var p = gridXY(s, t.latitude, t.longitude);
      x.beginPath();
      x.arc(p[0], p[1], 6, 0, 6.3);
      x.fillStyle = (t.active === false) ? '#9ca3af' : protoColor(t.protocol);
      x.fill();
      x.lineWidth = 2;
      x.strokeStyle = '#fff';
      x.stroke();
    }
    // 飞手点（橙色菱形）+ 连线
    for (i = 0; i < tracks.length; i++) {
      var t2 = tracks[i];
      if (noOp(t2)) continue;
      var o = gridXY(s, t2.op_latitude, t2.op_longitude);
      if (!noPos(t2)) {
        var d = gridXY(s, t2.latitude, t2.longitude);
        x.setLineDash([4, 3]);
        x.strokeStyle = '#e67e22';
        x.lineWidth = 1.5;
        x.beginPath(); x.moveTo(o[0], o[1]); x.lineTo(d[0], d[1]); x.stroke();
        x.setLineDash([]);
      }
      x.save();
      x.translate(o[0], o[1]);
      x.rotate(Math.PI / 4);
      x.fillStyle = '#e67e22';
      x.fillRect(-5, -5, 10, 10);
      x.lineWidth = 2;
      x.strokeStyle = '#fff';
      x.strokeRect(-5, -5, 10, 10);
      x.restore();
    }
    // 中心十字与比例尺文字
    x.strokeStyle = '#bbb';
    x.beginPath(); x.moveTo(160, 150); x.lineTo(160, 170); x.stroke();
    x.beginPath(); x.moveTo(150, 160); x.lineTo(170, 160); x.stroke();
    x.fillStyle = '#555';
    x.font = '11px sans-serif';
    x.fillText(s.mpp + ' 米/像素（网格间距 40 像素）', 8, 312);
    x.fillStyle = '#0a7d43';
    x.beginPath(); x.arc(160, 160, 4, 0, 6.3); x.fill();
    x.fillStyle = '#555';
    x.fillText('中心=网格原点', 170, 164);
  }

  function fitNow() {
    try {
      if (!m || !AM) return;
      var pts = [];
      for (var k in lay) {
        var l = lay[k];
        if (l.d) pts.push(l.d.getCenter());
        if (l.o) pts.push(l.o.getCenter());
      }
      if (!pts.length) return;
      if (pts.length > 1) m.setBounds(boundsOf(pts));
      else m.setZoomAndCenter(15, pts[0]);
    } catch (e) { /* 忽略 */ }
  }

  // 进入接收模式、容器已可见后调用：创建地图（幂等）
  function boot() {
    try {
      // 高德 JS 由页面 head 加载。热点无互联网或 Key 校验失败时取不到，
      // 此时不降级为纯列表，而是改用内置的离线网格底图继续展示位置
      var box = q('rxmapbox');
      if (!box) return;
      if (window._mapfail || !window.AMap || !window.AMap.Map) {
        mode = 'grid';
        drawRxGrid(lastTracks || []);
        return;
      }
      AM = window.AMap;
      var note = q('rxmapfail');
      if (note && note.parentNode) note.parentNode.removeChild(note);
      box.style.display = 'block';
      if (!m) {
        m = new AM.Map('rxmap', { zoom: 13, center: [114.05, 22.5], viewMode: '2D' });
        m.on('dragstart', function () { autoFit = false; });
        m.on('zoomstart', function () { autoFit = false; });
        var fb = q('rxfit');
        if (fb) fb.onclick = function () { autoFit = true; fitNow(); };
      }
      mode = 'map';
      var gd = q('rxgrid');
      if (gd) gd.style.display = 'none';
      var mp = q('rxmap');
      if (mp) mp.style.display = '';
      // 容器刚从 display:none 变为可见，必须刷新尺寸，否则底图错位/空白
      setTimeout(function () { try { m.resize(); } catch (e) {} }, 60);
    } catch (e) {
      fail('地图初始化失败：' + e);
    }
  }

  // 容器显示状态变化后调用
  function resize() {
    try {
      if (rm) rm.resize();
      if (mode === 'grid') { drawRxGrid(lastTracks || []); return; }
      if (m) m.resize();
    } catch (e) {}
  }

  // 每 2 秒的轮询结果交给这里
  var lastTracks = [];
  function update(tracks) {
    lastTracks = tracks || [];
    // 航迹积累放在一切渲染之前：无论当前是网格还是地图模式都要记录
    var i, t;
    if (tracks && tracks.length) {
      for (i = 0; i < tracks.length; i++) {
        t = tracks[i];
        if (t.active === false) continue;      // 离线目标没有新位置，不追加航迹
        if (!noPos(t)) pushHist(t.mac, t.latitude, t.longitude);
      }
    }
    if (mode === 'grid') { drawRxGrid(lastTracks); return; }
    if (mode !== 'map' || !m || !AM) {
      if (m) clearAll();
      return;
    }
    if (!tracks || !tracks.length) {
      clearAll();
      for (var hk in hist) delete hist[hk];    // 目标全部消失（后端已清除）时连航迹一起清
      return;
    }
    try {
      var seen = {}, pts = [];
      for (i = 0; i < tracks.length; i++) {
        t = tracks[i];
        seen[t.mac] = 1;
        var l = lay[t.mac];
        if (!l) l = lay[t.mac] = { d: null, o: null, line: null, trail: null, ring: null, t: t };
        l.t = t;
        var off = (t.active === false);

        if (!noPos(t)) {
          var dp = ampos(t.latitude, t.longitude);
          if (!l.d) {
            l.d = new AM.CircleMarker({ center: dp, radius: 7, strokeColor: '#fff', strokeWeight: 2,
              fillColor: off ? '#9ca3af' : protoColor(t.protocol),
              fillOpacity: off ? 0.55 : 0.95, map: m });
            l.d.on('click', (function (tt) {
              return function () { openInfo(ampos(tt.latitude, tt.longitude), popHtml(tt, true)); };
            })(t));
          } else {
            l.d.setCenter(dp);
            if (l.d.setOptions) l.d.setOptions({ fillColor: off ? '#9ca3af' : protoColor(t.protocol),
                                                 fillOpacity: off ? 0.55 : 0.95 });
          }
          pts.push(l.d.getCenter());
        } else if (l.d) {
          m.remove(l.d); l.d = null;
        }

        // 飞行航迹线：跟随目标位置历史逐段生长
        var h = hist[t.mac];
        if (h && h.length > 1) {
          var path = [];
          for (var hi = 0; hi < h.length; hi++) path.push(ampos(h[hi][0], h[hi][1]));
          if (!l.trail) l.trail = new AM.Polyline({ path: path, map: m });
          else l.trail.setPath(path);
          if (l.trail.setOptions) l.trail.setOptions(trailStyle(t));
        } else if (l.trail) {
          m.remove(l.trail); l.trail = null;
        }

        if (!noOp(t)) {
          var op = ampos(t.op_latitude, t.op_longitude);
          if (!l.o) {
            l.o = new AM.CircleMarker({ center: op, radius: 6, strokeColor: '#fff', strokeWeight: 2,
              fillColor: '#e67e22', fillOpacity: 0.95, map: m });
            l.o.on('click', (function (tt) {
              return function () { openInfo(ampos(tt.op_latitude, tt.op_longitude), popHtml(tt, false)); };
            })(t));
          } else {
            l.o.setCenter(op);
          }
          pts.push(l.o.getCenter());
          if (!l.line) {
            l.line = new AM.Polyline({ path: [], strokeColor: '#e67e22', strokeWeight: 1.5,
              strokeOpacity: 0.85, strokeStyle: 'dashed', map: m });
          }
          l.line.setPath([op, ampos(t.latitude, t.longitude)]);
        } else {
          if (l.o) { m.remove(l.o); l.o = null; }
          if (l.line) { m.remove(l.line); l.line = null; }
        }
      }
      // 清理已移除目标（后端 30 分钟后移除航迹时才会走到这里）
      for (var k in lay) {
        if (seen[k]) continue;
        var x = lay[k];
        if (x.d) m.remove(x.d);
        if (x.o) m.remove(x.o);
        if (x.line) m.remove(x.line);
        if (x.trail) m.remove(x.trail);
        if (x.ring) m.remove(x.ring);
        delete lay[k];
        delete hist[k];
      }
      if (focusMac && lay[focusMac] && lay[focusMac].ring) {
        var c = lay[focusMac].d ? lay[focusMac].d.getCenter()
          : (lay[focusMac].o ? lay[focusMac].o.getCenter() : null);
        if (c) lay[focusMac].ring.setCenter(c);
        else { m.remove(lay[focusMac].ring); lay[focusMac].ring = null; }
      }
      if (autoFit) fitNow();
    } catch (e) {
      fail('地图刷新失败：' + e);
    }
  }

  function clearAll() {
    try {
      for (var k in lay) {
        var x = lay[k];
        if (x.d) m.remove(x.d);
        if (x.o) m.remove(x.o);
        if (x.line) m.remove(x.line);
        if (x.trail) m.remove(x.trail);
        if (x.ring) m.remove(x.ring);
        delete lay[k];
      }
      focusMac = null;
    } catch (e) {}
  }

  // 点击接收列表卡片时聚焦到地图
  function focus(mac) {
    try {
      if (mode !== 'map' || !m || !AM) return;
      if (focusMac === mac) {            // 再点一次取消
        var old = lay[focusMac];
        if (old && old.ring) { m.remove(old.ring); old.ring = null; }
        focusMac = null;
        autoFit = true;
        return;
      }
      if (focusMac && lay[focusMac] && lay[focusMac].ring) {
        m.remove(lay[focusMac].ring);
        lay[focusMac].ring = null;
      }
      focusMac = mac;
      autoFit = false;
      var l = lay[mac];
      if (!l) return;
      var c = l.d ? l.d.getCenter() : (l.o ? l.o.getCenter() : null);
      if (!c) return;
      l.ring = new AM.Circle({ center: c, radius: 55, strokeColor: '#0f8a4d',
        strokeWeight: 2, strokeStyle: 'dashed', fillOpacity: 0, map: m });
      m.setZoomAndCenter(Math.max(m.getZoom(), 16), c);
      if (l.d) openInfo(c, popHtml(l.t, true));
      else if (l.o) openInfo(c, popHtml(l.t, false));
    } catch (e) {}
  }

  // ---- 航线回放：历史轨迹卡内的独立小地图 ----
  // 与实时地图共用同一份高德 JS，但容器（lgmap）与图层全部独立，互不干扰。
  // 容器不可见或高德不可用时返回 false，由页面自己退回 canvas 折线图。
  var rm = null, rlay = null, rpts = null;

  function replayEnd() {
    try {
      if (rm) { rm.destroy(); }
    } catch (e) {}
    rm = null; rlay = null; rpts = null;
  }

  function replay(boxId, pts) {
    try {
      if (window._mapfail || !window.AMap || !window.AMap.Map) { replayEnd(); return false; }
      AM = window.AMap;
      var box = q(boxId);
      if (!box || box.clientWidth < 40 || box.clientHeight < 40) return false;
      var ll = [], i;
      for (i = 0; pts && i < pts.length; i++) {
        var la = Number(pts[i].lat), lo = Number(pts[i].lon);
        if (!isFinite(la) || !isFinite(lo)) continue;
        if (la === 0 && lo === 0) continue;
        ll.push(ampos(la, lo));
      }
      if (!ll.length) { replayEnd(); return false; }
      if (!rm) {
        rm = new AM.Map(boxId, { zoom: 13, center: ll[0], viewMode: '2D' });
        rlay = {
          line: new AM.Polyline({ path: [], strokeColor: '#1565c0', strokeWeight: 4,
            strokeOpacity: 0.85, map: rm }),
          a: new AM.CircleMarker({ center: [0, 0], radius: 6, strokeColor: '#fff', strokeWeight: 2,
            fillColor: '#0f8a4d', fillOpacity: 1, map: rm }),
          b: new AM.CircleMarker({ center: [0, 0], radius: 6, strokeColor: '#fff', strokeWeight: 2,
            fillColor: '#c0392b', fillOpacity: 1, map: rm }),
          cur: new AM.CircleMarker({ center: [0, 0], radius: 7, strokeColor: '#1565c0', strokeWeight: 3,
            fillColor: '#fff', fillOpacity: 1, map: rm })
        };
      }
      rpts = ll;
      rlay.line.setPath(ll);
      rlay.a.setCenter(ll[0]);
      rlay.b.setCenter(ll[ll.length - 1]);
      rlay.cur.setCenter(ll[ll.length - 1]);
      if (ll.length > 1) rm.setBounds(boundsOf(ll));
      else rm.setZoomAndCenter(17, ll[0]);
      // 面板刚显示出来时容器尺寸可能还没定，下一帧再刷一次
      setTimeout(function () { try { rm.resize(); } catch (e) {} }, 60);
      return true;
    } catch (e) {
      replayEnd();
      return false;
    }
  }

  function replayMark(i) {
    try {
      if (!rm || !rlay || !rpts || !rpts.length) return;
      var k = (i < 0 || i >= rpts.length) ? rpts.length - 1 : i;
      rlay.cur.setCenter(rpts[k]);
      if (!rm.getBounds().contains(rpts[k])) rm.panTo(rpts[k]);
    } catch (e) {}
  }

  window.RXMAP = { boot: boot, update: update, resize: resize, focus: focus,
                   replay: replay, replayMark: replayMark, replayEnd: replayEnd };
})();
