"""页面校验：提取 PAGE_HTML，做 JS 语法与结构检查。

产出 tools/_page.html、tools/_page.js 供 jsdom_test.js / rx_render_test.js 使用。
"""
import io, os, re, subprocess, shutil

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "main", "crid_web.c")
OUT_DIR = os.path.join(ROOT, "tools")
NODE = shutil.which("node") or r"C:/Users/pc1/.workbuddy/binaries/node/versions/22.22.2-6/node.exe"

src = io.open(SRC, encoding="utf-8").read()


def extract_array(name):
    """扫描 C 源码取出 static const char NAME[] = ...; 内的字符串字面量并反转义。

    逐字符跟踪「是否在字符串内」，遇到字符串外的 ';' 即数组结束，
    这样不会把数组后面的 C 代码（如注释里的引号）误收进来。
    """
    decl = "static const char %s[] =" % name
    i = src.index(decl)
    k = i + len(decl)
    lits, cur, esc = [], None, False
    while k < len(src):
        c = src[k]
        if cur is None:
            if c == '"':
                cur, esc = [], False
            elif c == ';':
                break
        else:
            if esc:
                mapping = {'n': '\n', 't': '\t', 'r': '\r', '\\': '\\', '"': '"', "'": "'", '0': '\0'}
                cur.append(mapping.get(c, c))
                esc = False
            elif c == '\\':
                esc = True
            elif c == '"':
                lits.append("".join(cur))
                cur = None
            else:
                cur.append(c)
        k += 1
    if cur is not None:
        raise SystemExit("%s 数组未闭合" % name)
    return "\n".join(lits)   # 换行拼接仅用于可读性，不影响固件


html = extract_array("PAGE_HTML")
io.open(os.path.join(OUT_DIR, "_page.html"), "w", encoding="utf-8", newline="\n").write(html)
print("html len", len(html))

# 提取内联 script 并做语法检查
blocks = re.findall(r'<script>(.*?)</script>', html, re.S)
js = max(blocks, key=len) if blocks else ""
if not js:
    raise SystemExit("未找到内联 script")
io.open(os.path.join(OUT_DIR, "_page.js"), "w", encoding="utf-8", newline="\n").write(js)
r = subprocess.run([NODE, "--check", os.path.join(OUT_DIR, "_page.js")], capture_output=True, text=True)
print("JS check:", r.returncode, r.stderr[-400:])

# 接收端地图脚本：语法 + 隔离性校验（绝不能触碰发射端地图符号）
RXJS = os.path.join(ROOT, "main", "rxmap_page.js")
rx_src = io.open(RXJS, encoding="utf-8").read()
r_rx = subprocess.run([NODE, "--check", RXJS], capture_output=True, text=True)
print("rxmap JS check:", r_rx.returncode, r_rx.stderr[-400:])
code_only = "\n".join(l for l in rx_src.splitlines() if not l.strip().startswith(("*", "/*", "//")))
banned = [w for w in ("opMarker", "dMarker", "ginit", "dotIcon", "drawCircle", "initMap",
                      "drawGrid", "syncMarkers", "L.map('map')") if w in code_only]

# div 平衡
tags = re.findall(r'<(/?)div\b[^>]*?(/?)>', html)
depth = 0
for close, selfc in tags:
    if selfc:
        continue
    depth += -1 if close else 1
    if depth < 0:
        print("UNBALANCED at", close)
        break
print("div balance:", depth, "(0=ok), total div tags", len(tags))

# 关键标记：接收端已无地图、卡片与飞手位置保留
checks = {
    "html 闭合 </html>": "</html>" in html,
    "script 标签配对": html.count("<script") == html.count("</script>") == 3,
    "接收端地图容器在": "rxmapbox" in html and "id='rxmap'" in html,
    "地图为独立资源": "/rxmap.js?v=1" in html,
    "接收端地图逻辑不内联": "AM.Map('rxmap')" not in html and "L.map('rxmap')" not in html
                          and "initRxMap" not in html
                          and "updateRxMap" not in html and "rxFocus" not in html,
    # 页面里对地图模块的调用必须限定在这几个钩子上（含航线回放三个）
    "页面仅通过 RXMAP 钩子调用": all(
        tok in ("RXMAP.boot", "RXMAP.update", "RXMAP.resize", "RXMAP.focus",
                "RXMAP.replay", "RXMAP.replayMark", "RXMAP.replayEnd", "window.RXMAP",
                "RXMAP&&")
        for tok in re.findall(r"RXMAP\.\w+", html)),
    "离线网格容器在": "id='rxgrid'" in html and "id='rxgridnote'" in html,
    "标题已更新": "<title>ESP32-ChinaRemoteID_Scan_Sim</title>" in html
                and "ESP32-ChinaRemoteID<wbr>_Scan_Sim</span></h2>" in html
                and "中国 Remote ID 收发一体固件" in html,
    "接收端无自检代码": "selfCheck" not in html and "__probe" not in html,
    "无 /app.js 与 /api/pageinfo": "/app.js" not in html and "/api/pageinfo" not in html,
    "高德 JS API 已加载": ("webapi.amap.com/maps?v=2.0" in html
                       and "_AMapSecurityConfig" in html
                       and "unpkg.com/leaflet" not in html),
    "坐标转换层存在": all(t in html for t in ("cridW2G", "cridG2W", "apos"))
                    and all(t in rx_src for t in ("function w2g", "function g2w", "function ampos")),
    "卡片渲染保留": "function rxCard(" in html,
    "飞手位置保留": "飞手位置 (遥控站)" in html,
    "轮询保留": "async function pollRx()" in html,
    "保存/恢复初始保留": "async function save()" in html and "async function resetCfg()" in html,
    "地图脚本语法通过": r_rx.returncode == 0,
    "地图脚本零越界": not banned,
    "地图脚本只暴露 RXMAP": rx_src.count("window.RXMAP") == 1,
    # 手机窄屏横向溢出回归：网格子项必须可收缩，长文本必须可断行，
    # 底部按钮必须是等分网格（曾用 flex:1 + flex:0 0 34% 混排，窄屏顶出右边界）
    "窄屏:网格子项可收缩": ".grid>*{min-width:0}" in html,
    "窄屏:长文本可断行": "overflow-wrap:anywhere" in html,
    "窄屏:按钮等分网格": ".actions{display:grid;grid-template-columns:1fr 1fr;gap:10px;min-width:0}" in html,
    "窄屏:无百分比 flex 混排": "flex:0 0 34%" not in html,
    # 高度模型：相对高度由「海拔 − 地面海拔」推导，波动幅度可填 0 固定高度
    "高度:地面海拔输入存在": "id='ground_altitude'" in html,
    "高度:波动幅度输入存在": "id='altitude_wave'" in html,
    "高度:三联动脚本存在": "function altSync(" in html and "altSync('load')" in html,
    "高度:波动说明可固定": "填 0 可固定高度" in html,
    # 新增可自定义参数：气压高度 / 航向 / 垂直速度 / 高度基准 / 遥控站位置类型
    "新增:气压高度输入": "id='baro_altitude'" in html,
    "新增:航向与来源": "id='heading'" in html and "id='heading_mode'" in html,
    "新增:垂直速度与来源": "id='speed_vertical'" in html and "id='vspd_mode'" in html,
    "新增:高度基准": "id='height_type'" in html and "起飞点高度" in html,
    "新增:遥控站位置类型": "id='operator_location_type'" in html and "实时 GNSS" in html,
    "新增:声明项整行": "class='full oldstd'" in html and "class='full newstd'" in html,
    # 四个来源/基准选择必须与其他下拉一致：自定义点击面板，不是原生 select
    "交互:四个下拉都改自定义面板": all("<div class='dd' id='dd%d'" % n for n in (5, 6, 7, 8)),
    "交互:已无原生 select": "<select id='heading_mode'" not in html
                          and "<select id='vspd_mode'" not in html
                          and "<select id='height_type'" not in html
                          and "<select id='operator_location_type'" not in html,
    "交互:下拉走通用构造器": ("function ddMake(" in html
                          and "ddMake('5','heading_mode'" in html
                          and "ddMake('8','operator_location_type'" in html),
    "交互:加载后回填下拉文案": "ddSync('heading_mode');ddSync('vspd_mode')" in html,
    "新增:巡游提示含来源": "不随轨迹切线变化" in html and "不随高度波动变化" in html,
    # 「被其他参数覆盖」这一类坑：手动填数值必须自动切到固定，否则巡游会改回去
    "覆盖:手动输入自动切固定": ("function bindFixVal(" in html
                             and "bindFixVal('heading','heading_mode')" in html
                             and "bindFixVal('speed_vertical','vspd_mode')" in html),
    "覆盖:高度随波动摆动已说明": "两者都会随「高度波动幅度」" in html,
    "覆盖:速度与轨迹不符有警告": "容易被判为伪造" in html,
    # 两个频段都放开自由选信道：5.8G 允许 149-165（20 MHz 网格），默认 149
    "信道:5.8G 可选149-165": "Wi-Fi 信道 (149/153/157/161/165)" in html,
    "信道:5.8G 不再禁用输入": "c.disabled=true" not in html,
    "信道:2.4G 仍可选1-13": "Wi-Fi 信道 (1-13)" in html,
    "信道:切频段会还原对应默认值": ("c.value=(LASTCFG&&LASTCFG.channel_5g)||149" in html
                                and "c.value=(LASTCFG&&LASTCFG.channel)||6" in html),
    "信道:保存时按频段提交5G信道": "d.channel_5g=_b===1?d.channel:(_L.channel_5g||149)" in html,
    # 说明信息一律折叠（点击展开），不允许平铺把卡片撑高
    "折叠:飞行参数说明": "<summary>说明：高度换算与航向/垂直速度来源</summary>" in html,
    "折叠:巡游说明": "<summary>说明：轨迹速度与报文速度</summary>" in html,
    "折叠:飞手说明": "<summary>说明：飞手坐标与无人机位置</summary>" in html,
    "折叠:无平铺长说明": ("class='note'>相对高度" not in html
                       and "class='note' id='patrolCalc'" not in html
                       and "class='note'>修改飞手坐标" not in html),
    # 两列自平衡：飞手位置挪到左列（身份信息卡之后、飞行参数列之前）
    "布局:飞手位置在左列": (html.find("id='operator_id'") < html.find("<h3>飞手位置</h3>")
                          < html.find("<h3>飞行参数</h3>")),
    # 顶部横幅：项目标题 + 仓库地址 + 右上角固件升级入口（含当前版本号）
    # 标题里放 <wbr>：手机窄屏只在「_Scan_Sim」前断行，不会把 ID 拆到中间
    "头部:项目标题": ("<h2><span class='dot'></span><span class='hdr-nm'>"
                  "ESP32-ChinaRemoteID<wbr>_Scan_Sim</span></h2>") in html,
    "头部:仓库地址": ("https://github.com/sd1471123/esp32-ChinaRemoteID_Scan_Sim" in html
                  and "target='_blank'" in html),
    # 地址整行独占 + 不折行：整条 url 在窄屏也要一行放下
    "头部:地址不折行": "white-space:nowrap" in html,
    "头部:升级入口在右上角": (html.find("id='otatoggle'") < html.find("<div class='wrap'>")
                          and 0 < html.find("id='otatoggle'")),
    "头部:入口含版本号": ("id='otavh'" in html
                     and html.find("id='otavh'") > html.find("id='otatoggle'")
                     and "hv.textContent='v'+(OTA.ver" in html),
    # S3（2.4G-only）：频段二选一整块 + 说明里的 2.4G/5.8G 那句一起收起
    "频段:无5G时整块隐藏": ("id='bandbox'" in html and "id='bandln'" in html
                       and "if(!j.has5g)" in html),
    # 固件升级（OTA）：顶部弹层 + 裸流上传 + 上传进度 + 重启后比对版本
    "OTA:面板存在": ("id='otamask'" in html and "<h4>固件升级 (OTA)</h4>" in html),
    "OTA:版本/分区/容量信息": all(("id='%s'" % i) in html
                            for i in ('otaver', 'otapart', 'otacan')),
    "OTA:文件选择与按钮": ("id='otafile'" in html and "onclick='otaStart()'" in html),
    "OTA:进度条": "id='otabar'" in html and "id='otafill'" in html,
    "OTA:裸流上传带令牌": ("'/api/ota/upload'" in html
                       and "'application/octet-stream'" in html
                       and "'X-OTA-Token'" in html),
    "OTA:用XHR拿上传进度": "x.upload.onprogress" in html,
    "OTA:升级时暂停轮询": "if(otaBusy)return;" in html,
    "OTA:重启后比对版本再刷新": ("function otaWaitReboot(" in html
                            and "location.reload()" in html),
    "OTA:升级说明折叠": "<summary>说明：升级流程、断电保护与风险</summary>" in html,
    # 历史轨迹（接收端持久化日志）：只有接收模式落盘，发射模式整卡隐藏
    "轨迹:卡片存在": ("id='logbox'" in html and "历史轨迹" in html
                  and "id='lghd'" in html),
    "轨迹:标题可折叠": ("onclick='logFold()'" in html and "id='lgbody'" in html
                    and "id='lgtog'" in html),
    "轨迹:详情可收起": ("id='lgdet'" in html and "onclick='logClose()'" in html
                    and "收起轨迹" in html),
    "轨迹:仅接收端显示": ("class='card span2 rxonly' id='logbox'" in html
                       and "lg.style.display=rx?'':'none'" in html
                       and "if(roleTx())return;" in html),
    "轨迹:统计三栏": all(("id='%s'" % i) in html for i in ('lgcnt', 'lgused', 'lgrange')),
    "轨迹:容量进度条": "class='lgbar'" in html and "id='lgfill'" in html,
    "轨迹:目标列表容器": "id='lgtargets'" in html and "id='lgpoints'" in html,
    "轨迹:导出与清空按钮": "onclick='logExport()'" in html and "onclick='logClear()'" in html,
    "轨迹:四个接口都在": all(("/api/log/%s" % i) in html
                        for i in ('info', 'points', 'export', 'clear')),
    "轨迹:轮询刷新": "setInterval(logRefresh,8000)" in html,
    "轨迹:未对时降级为上面计时": ("上电 '" in html and "fmtT(" in html),
    # 分页：30 条一页，按 matched 算总页数，不封顶
    "轨迹:每页30条不封顶": ("const LG_PER=30;" in html and "LG_MAXP" not in html),
    "轨迹:分页带偏移": ("'&offset='+(lgPage*LG_PER)" in html),
    "轨迹:页码按钮": ("data-pg=" in html and "上一页" in html and "下一页" in html),
    # 航线回放：地图走独立模块 RXMAP.replay，页内只留 canvas 兜底
    "轨迹:回放控制": all(("id='%s'" % i) in html for i in ('lgpp', 'lgrs', 'lgnow', 'lgrate')),
    "轨迹:地图与canvas兜底": ("id='lgmap'" in html and "id='lgcv'" in html
                          and "RXMAP.replay(" in html and "function lgCanvas(){" in html),
    # 回放用的是所有页合并后的完整航线，不是当前页那 30 条
    "轨迹:回放合并全部页": ("lgRebuildPath" in html and "lgAllLoaded" in html
                        and "lgPages[lgPage]=lgRev" in html),
    "轨迹:后台补齐剩余页": ("async function lgFill(){" in html
                        and "'&offset='+(p*LG_PER)" in html),
    "轨迹:地图喂完整航线": "RXMAP.replay('lgmap',lgPath)" in html,
    "轨迹:回放跨页自动翻页": ("p.pg!==lgPage&&lgPages[p.pg]" in html
                        and "lgPath[lgPlay].ri" in html),
    "轨迹:说明写出合并全部页": ("合并成一条完整航线" in html
                           and "页数不封顶" in html),
    "轨迹:说明折叠": "<summary>说明：记录了什么、能存多久、时间为什么不对</summary>" in html,
    "轨迹:说明写出降采样与容量": ("最快 5 秒一条" in html and "6.5 万条" in html),
    # 记录开关：固件上电默认关闭，页面授时成功后才自动打开
    "轨迹:记录开关按钮": ("id='lgsw'" in html
                      and "onclick='logToggle();event.stopPropagation()'" in html
                      and "记录：关" in html),
    # 开关挪到卡片标题右侧、紧挨「收起/展开」的左边；点开关要阻断冒泡，别把卡片折叠了
    "轨迹:记录开关在收起左侧": (html.find("id='lgsw'") >= 0
                          and html.find("id='lgtog'") > html.find("id='lgsw'")
                          and "event.stopPropagation()" in html),
    # 单目标删除：列表每行一个「删除」，走 /api/log/del，删完刷新列表
    "轨迹:单目标删除按钮": ('data-del="' in html and "function logDel(mac){" in html),
    "轨迹:删除接口": ("/api/log/del" in html and "body:JSON.stringify({mac:mac})" in html),
    "轨迹:删除后刷新并收起": ("if(lgMac===mac)logClose();logRefresh();" in html),
    "轨迹:授时不再自动开记录": ("lgAutoOn" not in html and "lgoff" not in html),
    "轨迹:开关改动即保存": "已保存" in html,
    "授时:状态条存在": "id='tstat'" in html,
    # 状态条放在「运行模式」卡片内（该卡不带 txonly），发射/接收两种角色都常驻可见，
    # 且必须早于 txonly 区块出现——否则说明又被塞回只有发射页才显示的地图卡里了
    "授时:状态条在运行模式内": (html.find("id='tstat'") > html.find("<h3>运行模式</h3>")
                         and html.find("id='tstat'") < html.find("class='lbl'>工作角色")),
    "授时:状态条不属于发射专属": (html.find("id='tstat'") < html.find("class='col txonly'")
                          or html.find("class='col txonly'") < 0),
    "授时:状态由轮询驱动": "tStat(!!j.tsync,j.tnow);" in html,
    "授时:显示未校准含义": "报文时间字段按「未知」发送" in html,
    "授时:成功显示设备时钟": "时间已校准 · 设备时钟 " in html,
    "授时:失败显示原因": "授时失败 · " in html,
    "授时:失败退避重试": "setTimeout(syncTime,2000*tTries);" in html,
    "授时:蓝牙模式走GET": "/api/time?ms=" in html,
    "授时:设备重启后自动补授时": "function tAuto(){" in html and "if(tLast===0)syncTime();" in html,
    "授时:蓝牙模式开记录走GET": "/api/log/enable?on=" in html,
    "轨迹:开关接口": "/api/log/enable" in html and "body:JSON.stringify({on:on?1:0})" in html,
    "轨迹:开关回填设备状态": "if(j.en!==undefined)lgSw(j.en);" in html,
    "轨迹:说明写出默认开启": "记录默认开启" in html,
    # 蓝牙取数：https + Web Bluetooth，连上后 /api 全走 BLE，Wi-Fi 可以腾出来
    "蓝牙:连接按钮": ("id='blebtn'" in html and "onclick='bleGo()'" in html
                  and "id='bleoff'" in html),
    "蓝牙:UUID 与服务端一致": all(u in html for u in (
        "6e400001-b5a3-f393-e0a9-e50e24dcca9e",
        "6e400002-b5a3-f393-e0a9-e50e24dcca9e",
        "6e400003-b5a3-f393-e0a9-e50e24dcca9e")),
    "蓝牙:必须 https": "location.protocol!=='https:'" in html,
    "蓝牙:按名称筛选设备": "filters:[{namePrefix:'ESP32-CRID'}]" in html,
    "蓝牙:帧解析四类": all(("t===%d" % i) in html for i in (1, 2, 3, 4)),
    "蓝牙:串行化请求": "const p=bleQ.then(function(){return bleDo(path);})" in html,
    "蓝牙:fetch 只拦 GET /api": ("s.indexOf('/api/')===0" in html
                          and "window.fetch=function(u,o)" in html),
    "蓝牙:说明写出关 Wi-Fi 看地图": "可以把 Wi-Fi 关掉" in html,
    # http 页面必须给出一步到位的 https 入口，否则用户只会看到「不支持蓝牙」
    "蓝牙:http 下给 https 入口": ("id='blelnk'" in html
                            and "改用 https 打开" in html
                            and "l.style.display=(!bleOn&&http)" in html),
    "蓝牙:点按钮直接跳 https": "location.href='https://'+location.host+'/'" in html,
    "蓝牙:断线自动重连": ("bleRetry<5" in html
                     and "bleAttach(bleDev).catch" in html),
    "蓝牙:已授权设备免二次弹窗": "navigator.bluetooth.getDevices" in html,
    # 热点密码（WPA2）：挡住陌生人连入热点改参数 / 上传固件
    "密码:输入框存在且限长63": "id='ap_password'" in html and "maxlength='63'" in html,
    "密码:紧跟在 SSID 之后": 0 < html.find("id='ssid'") < html.find("id='ap_password'")
                            < html.find("id='channel'"),
    "密码:提示留空等于开放": "留空 = 开放热点" in html,
    "密码:说明折叠": "<summary>说明：热点密码与设备安全</summary>" in html,
    "密码:说明写出改后要重连": ("所有已连接的手机都会被断开" in html
                          and "串口日志开机会打印当前 SSID 与口令" in html),
    "密码:保存后提示用新密码重连": "热点密码已修改，请用新密码重新连接" in html,
    "密码:随配置一起上报": "'ap_password'" in html and "d.ap_password" in html,
    "密码:OTA说明改为需连热点": "热点默认开启 WPA2 口令" in html,
    # 机型预设：只允许 FAA 已登记序列号的条目，前缀由官方序列号推导
    "机型:表名改为 MDL": ("const MDL=[" in html and "MDL.forEach" in html
                      and "const DJI=[" not in html),
    "机型:五个分组齐全": all(("'%s'" % g) in html for g in
                       ("消费级", "穿越机", "行业级", "植保", "物流", "其他厂商")),
    "机型:写出官方来源": "FAA UAS Declaration of Compliance" in html,
    "机型:写出核对入口": "uasdoc.faa.gov" in html and "Serial Numbers" in html,
    "机型:未登记型号作为测试预设": "未登记型号作为测试预设" in html,
    "机型:测试预设带 -?- 标记": ("MDL_BAD" in html and "'-?-'" in html
                             and "发射报文里的机型名称不带该标记" in html),
    "机型:短前缀也补足 20 位": "Math.max(20-p.length,0)" in html,
    "机型:Mini 3 Pro 用官方号段": "'1581F6L5'" in html and "'1581F4XF'" not in html,
    "机型:模板语法正确": "['1581F6Q8','Matrice 3TD']" in html
                    and "['1581F6QA','Matrice 3D']" in html,
}
for k, v in checks.items():
    print(("OK   " if v else "FAIL ") + k)
if r.returncode != 0 or depth != 0 or not all(checks.values()):
    raise SystemExit(1)
