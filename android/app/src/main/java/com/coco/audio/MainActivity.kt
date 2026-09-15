package com.coco.audio

import android.Manifest
import android.app.PendingIntent
import android.app.PictureInPictureParams
import android.app.RemoteAction
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.drawable.Icon
import android.os.Build
import android.os.Bundle
import android.util.Rational
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.shadow
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.DialogProperties
import androidx.core.content.ContextCompat
import com.coco.audio.net.WsClient
import com.coco.audio.service.CallService
import com.coco.audio.update.AppUpdater
import kotlinx.coroutines.delay
import org.json.JSONObject

// 方案A（iOS 风）配色
private val Bg = Color(0xFFF2F2F7)
private val Green = Color(0xFF34C759)
private val Red = Color(0xFFFF3B30)
private val Blue = Color(0xFF007AFF)
private val KeyFill = Color(0x1F787880)
private val Ink = Color(0xFF1C1C1E)
private val Sub = Color(0xFF8E8E93)

class MainActivity : ComponentActivity() {
    private val permLauncher = registerForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) {
        WsClient.connect()
    }
    /** 当前是否处于画中画小窗（通话中按 Home 后） */
    private var inPip by mutableStateOf(false)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent { MaterialTheme { App(inPip) } }
        ensurePermissions()
    }

    /**
     * 通话页缩小：通话中用户按 Home / 切到别的 App 时，把通话页缩成系统画中画小窗浮在其他 App 上面
     * （可拖动、点一下弹出"挂断"按钮、点两下回全屏）。用的是系统 PiP，不需要"悬浮窗"权限，Android 8.0 起支持。
     * 8.0 以下的手机没有这功能，按 Home 就是普通退到后台，通话靠前台服务继续。
     */
    private fun pipParams(): PictureInPictureParams? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return null
        val inCall = WsClient.isInCall()
        val b = PictureInPictureParams.Builder().setAspectRatio(Rational(3, 4))
        // 小窗里 App 自己的按钮点不到（系统不把触摸给画中画窗口），挂断要做成系统的"远程按钮"：点它 → 直接叫 CallService 停
        if (inCall) {
            val stop = Intent(this, CallService::class.java).setAction(CallService.ACTION_STOP)
            val pi = PendingIntent.getService(this, 1, stop, PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
            b.setActions(listOf(RemoteAction(Icon.createWithResource(this, android.R.drawable.ic_menu_close_clear_cancel), "挂断", "挂断通话", pi)))
        } else b.setActions(emptyList())
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) b.setAutoEnterEnabled(inCall)   // Android 12+ 手势回桌面也能直接缩
        return b.build()
    }

    fun refreshPipParams() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) pipParams()?.let { setPictureInPictureParams(it) }
    }

    override fun onUserLeaveHint() {
        super.onUserLeaveHint()
        enterPip()
    }

    /** 通话页左上角"缩小"按钮 / 按 Home 都走这里：缩成小浮窗。低于 Android 8.0 或没在通话中：什么都不做 */
    fun enterPip(): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O || !WsClient.isInCall() || isInPictureInPictureMode) return false
        val p = pipParams() ?: return false
        return try { enterPictureInPictureMode(p) } catch (e: IllegalStateException) { false }   // 个别 ROM 关了画中画权限会抛
    }

    override fun onPictureInPictureModeChanged(isInPictureInPictureMode: Boolean, newConfig: Configuration) {
        super.onPictureInPictureModeChanged(isInPictureInPictureMode, newConfig)
        inPip = isInPictureInPictureMode
    }

    private fun ensurePermissions() {
        val perms = mutableListOf(Manifest.permission.RECORD_AUDIO)
        if (Build.VERSION.SDK_INT >= 33) perms.add(Manifest.permission.POST_NOTIFICATIONS)
        val missing = perms.filter { ContextCompat.checkSelfPermission(this, it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isEmpty()) WsClient.connect() else permLauncher.launch(missing.toTypedArray())
    }
}

private fun startCall(ctx: Context, id: String) {
    val i = Intent(ctx, CallService::class.java).setAction(CallService.ACTION_START).putExtra(CallService.EXTRA_DEVICE_ID, id)
    ContextCompat.startForegroundService(ctx, i)
}
private fun stopCall(ctx: Context) {
    ctx.startService(Intent(ctx, CallService::class.java).setAction(CallService.ACTION_STOP))
}

@Composable
private fun App(inPip: Boolean = false) {
    val ctx = LocalContext.current
    val call by WsClient.call.collectAsState()
    val presence by WsClient.deviceOnline.collectAsState()
    val signal by WsClient.deviceSignal.collectAsState()
    val wifiList by WsClient.wifiList.collectAsState()
    val wifiMeta by WsClient.wifiMeta.collectAsState()
    val update by WsClient.appUpdate.collectAsState()
    var deviceId by remember { mutableStateOf("") }
    var showSettings by remember { mutableStateOf(false) }
    var pwdSsid by remember { mutableStateOf<String?>(null) }
    var wifiDialog by remember { mutableStateOf(false) }   // 配网弹窗开着（点"配网"立刻开，先显示"加载中"，列表到了再换成列表）
    var wifiRetry by remember { mutableStateOf(0) }        // 点"重试"的次数，用来重启超时计时
    fun startWifiScan() { WsClient.clearWifiList(); WsClient.requestWifiScan(deviceId); wifiRetry++ }

    fun needId(): Boolean {
        if (deviceId.length >= 6) return true
        Toast.makeText(ctx, "请先输入 6 位设备 ID", Toast.LENGTH_SHORT).show()
        return false
    }

    // 输入满 6 位时查询在线
    LaunchedEffect(deviceId) { if (deviceId.length >= 6) { WsClient.ensureConnected(); WsClient.checkDeviceStatus(deviceId) } }

    val inCall = call is WsClient.Call.Calling || call is WsClient.Call.InCall
    val online = presence?.let { it.first == deviceId && it.second } ?: false
    // 板子（不是手机）的网络状态：只认当前输入的这台设备、且在线时才显示
    val sig = signal?.takeIf { it.deviceId == deviceId && online }

    // 通话状态一变就刷新画中画参数（Android 12+ 的"自动进入"只在通话中开）
    LaunchedEffect(inCall) { (ctx as? MainActivity)?.refreshPipParams() }

    // 画中画小窗：只画一个精简的通话卡片（设备号 + 状态）。挂断是系统按钮（点小窗弹出），点两下 / 点"全屏"回大窗。
    // 通话在小窗状态下结束了 → 1.5 秒后自动把小窗收掉（系统不允许 App 从 PiP 直接回大窗，只能关掉）
    if (inPip) {
        LaunchedEffect(inCall) { if (!inCall) { delay(1500); (ctx as? MainActivity)?.finish() } }
        PipCallScreen(deviceId, call is WsClient.Call.InCall, inCall)
        return
    }

    Box(Modifier.fillMaxSize().background(Bg)) {
        if (inCall) {
            InCallScreen(deviceId, call is WsClient.Call.InCall, netText(sig), onEnd = { stopCall(ctx) },
                onShrink = {
                    val ok = (ctx as? MainActivity)?.enterPip() ?: false
                    if (!ok) Toast.makeText(ctx, if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) "这台手机系统太老，不支持小窗" else "缩小失败：请在系统设置里允许“心声”使用画中画", Toast.LENGTH_LONG).show()
                })
        } else {
            DialerScreen(
                deviceId = deviceId,
                online = online,
                signal = sig,
                onDigit = { if (deviceId.length < 10) deviceId += it },
                onDelete = { if (deviceId.isNotEmpty()) deviceId = deviceId.dropLast(1) },
                onCall = { if (needId() && !WsClient.isInCall()) startCall(ctx, deviceId) },
                onSettings = { if (needId()) showSettings = true },
                onWifi = { if (needId()) { wifiDialog = true; startWifiScan() } }
            )
        }
    }

    if (showSettings) SettingsSheet(deviceId, sig, onDismiss = { showSettings = false })

    // App 新版本提示（服务器连接时下发）。通话中不打断，挂断后再弹；强制更新的框关不掉、只能更新
    update?.let { if (!inCall) UpdateDialog(it) }

    // WiFi 扫描结果：这是**板子**扫到的、板子周围的 2.4G WiFi（板子收不到 5G），不是手机的 WiFi 列表。
    // 同名只留一条（老固件会把同一路由器的多个 AP 重复列出来）、可滚动（原来一多就被裁掉看不见后面的）
    // 配网弹窗：点"配网"立刻弹出，先转圈"加载中"；板子列表到了换成列表；15 秒没到 / 服务器回 error → 提示 + 重试
    if (wifiDialog && pwdSsid == null && wifiList.isEmpty()) {
        var timedOut by remember(wifiRetry) { mutableStateOf(false) }
        LaunchedEffect(wifiRetry) { timedOut = false; delay(15000); if (WsClient.wifiList.value.isEmpty()) timedOut = true }
        val err = wifiMeta?.error
        val closeDialog = { wifiDialog = false; WsClient.clearWifiList() }
        AlertDialog(
            onDismissRequest = closeDialog,
            title = { Text("设备周围的 WiFi") },
            text = {
                Column(Modifier.fillMaxWidth().padding(vertical = 12.dp), horizontalAlignment = Alignment.CenterHorizontally) {
                    when {
                        err != null -> Text("扫描失败：$err", fontSize = 14.sp, color = Red)
                        timedOut -> Text("15 秒没收到设备的扫描结果。设备可能刚重启、或网络不稳，点“重试”再来一次。", fontSize = 13.sp, color = Sub)
                        else -> {
                            CircularProgressIndicator(color = Blue, strokeWidth = 3.dp, modifier = Modifier.size(36.dp))
                            Spacer(Modifier.height(14.dp))
                            Text("正在让设备扫描周围的 WiFi…", fontSize = 14.sp, color = Ink)
                            Spacer(Modifier.height(4.dp))
                            Text("一般 3~5 秒。设备只能收到 2.4G。", fontSize = 12.sp, color = Sub)
                        }
                    }
                }
            },
            confirmButton = { if (err != null || timedOut) TextButton(onClick = { startWifiScan() }) { Text("重试") } },
            dismissButton = { TextButton(onClick = closeDialog) { Text("取消") } }
        )
    }
    if (wifiDialog && wifiList.isNotEmpty() && pwdSsid == null) {
        val meta = wifiMeta
        val uniq = remember(wifiList) { wifiList.filter { it.optString("ssid").isNotEmpty() }.distinctBy { it.optString("ssid") } }
        val scanned = remember(uniq) { uniq.map { it.optString("ssid") }.toSet() }
        // 预存 / 记住的里面这次没扫到的（不在附近或只开了 5G），单独列一行
        val known = remember(meta) { (listOfNotNull(meta?.preset) + (meta?.saved?.map { it.ssid } ?: emptyList())).distinct() }
        val missing = known.filter { it !in scanned }
        AlertDialog(
            onDismissRequest = { wifiDialog = false; WsClient.clearWifiList() },
            title = { Text("设备周围的 WiFi") },
            text = {
                Column {
                    // 现在连着谁
                    val cur = meta?.current
                    Text(if (!cur.isNullOrEmpty()) "设备当前连接：$cur" else "设备当前没有连 WiFi（走 4G 或未联网）",
                        fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = if (!cur.isNullOrEmpty()) Green else Sub)
                    Spacer(Modifier.height(4.dp))
                    Text("下面是设备（板子）扫到的 2.4G WiFi，按信号从强到弱，共 ${uniq.size} 个。设备收不到 5G，只在 5G 频段的路由器不会出现。",
                        fontSize = 12.sp, color = Sub)
                    Spacer(Modifier.height(6.dp))
                    Column(Modifier.heightIn(max = 340.dp).verticalScroll(rememberScrollState())) {
                        uniq.forEach { item ->
                            val ssid = item.optString("ssid")
                            val isCur = ssid == cur
                            val isPreset = meta?.preset != null && ssid == meta.preset
                            val isSaved = meta?.saved?.any { it.ssid == ssid } == true
                            Row(
                                Modifier.fillMaxWidth().clickable { pwdSsid = ssid }.padding(vertical = 10.dp),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.weight(1f)) {
                                    // ★ = 板子里有这个 WiFi 的密码（预存蓝星、配过的灰星），点它密码会自动填上
                                    if (isPreset || isSaved) { Text("★", fontSize = 14.sp, color = if (isPreset) Blue else Sub); Spacer(Modifier.width(6.dp)) }
                                    Text(ssid, color = if (isCur) Green else Ink, fontWeight = if (isCur) FontWeight.SemiBold else FontWeight.Normal)
                                    if (isCur) Tag("当前", Green)
                                }
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    SignalBars(level = signalLevel(item.optInt("rssi")), color = Sub)
                                    Spacer(Modifier.width(6.dp))
                                    Text("${item.optInt("rssi")} dBm", color = Sub, fontSize = 12.sp)
                                }
                            }
                        }
                    }
                    if (missing.isNotEmpty()) {
                        Spacer(Modifier.height(6.dp))
                        Text("★ 但这次没扫到：${missing.joinToString("、")}（不在附近，或路由器只开了 5G）", fontSize = 11.sp, color = Sub)
                    }
                    if (meta != null && (meta.preset != null || meta.saved.isNotEmpty())) {
                        Spacer(Modifier.height(4.dp))
                        Text("★ = 设备里已存密码（蓝星是出厂预存，灰星是配过的），点它密码自动填好；设备开机先连蓝星，再按最近用过的顺序连灰星。",
                            fontSize = 11.sp, color = Sub)
                    }
                }
            },
            confirmButton = { TextButton(onClick = { startWifiScan() }) { Text("重新扫描") } },
            dismissButton = { TextButton(onClick = { wifiDialog = false; WsClient.clearWifiList() }) { Text("取消") } }
        )
    }

    // WiFi 密码输入。板子里存过这个 WiFi（★）的话密码自动填上，改不改都行
    pwdSsid?.let { ssid ->
        val known = wifiMeta?.passOf(ssid)
        var pwd by remember(ssid) { mutableStateOf(known ?: "") }
        AlertDialog(
            onDismissRequest = { pwdSsid = null },
            title = { Text("连接至 $ssid") },
            text = {
                Column {
                    OutlinedTextField(value = pwd, onValueChange = { pwd = it }, label = { Text("WiFi 密码") }, singleLine = true)
                    if (known != null) { Spacer(Modifier.height(6.dp)); Text("已自动填入设备里保存的密码，直接发送即可；密码改过就在上面改。", fontSize = 11.sp, color = Sub) }
                }
            },
            confirmButton = {
                TextButton(onClick = {
                    WsClient.sendWifiConfig(deviceId, ssid, pwd)
                    Toast.makeText(ctx, "配网指令已发送，设备会保存并重启联网", Toast.LENGTH_LONG).show()
                    pwdSsid = null; wifiDialog = false; WsClient.clearWifiList()
                }) { Text("发送并测试") }
            },
            dismissButton = { TextButton(onClick = { pwdSsid = null }) { Text("取消") } }
        )
    }
}

/**
 * 新版本对话框。
 * - 强制（force）：不能点外面/返回键关闭，没有"稍后"，只有"立即更新"和"浏览器下载"两条路；不装完新版就一直挡着。
 * - 非强制：多一个"稍后"，本次运行不再提示。
 * 点"立即更新"→ App 内下载（显示进度）→ 自动拉起系统安装器；若系统先要求"允许安装未知应用"，打开后回来再点"安装"。
 */
@Composable
private fun UpdateDialog(u: WsClient.AppUpdate) {
    val ctx = LocalContext.current
    val st by AppUpdater.state.collectAsState()
    val s = st
    val busy = s is AppUpdater.State.Downloading
    // 这一版之前已经下载完整的话直接给"安装"
    val cached = remember(u.versionCode) { AppUpdater.existing(ctx, u.versionCode, u.size) }
    val ready: java.io.File? = (s as? AppUpdater.State.Ready)?.file ?: cached
    AlertDialog(
        onDismissRequest = { if (!u.force && !busy) WsClient.dismissUpdate() },
        properties = DialogProperties(dismissOnBackPress = !u.force && !busy, dismissOnClickOutside = false),
        title = { Text(if (u.force) "需要更新才能继续使用" else "发现新版本") },
        text = {
            Column {
                Text("最新版本 ${u.versionName}，当前 ${BuildConfig.VERSION_NAME}" + (u.size?.let { "，约 ${"%.1f".format(it / 1048576.0)} MB" } ?: ""),
                    fontSize = 13.sp, color = Sub)
                if (u.notes.isNotBlank()) { Spacer(Modifier.height(8.dp)); Text(u.notes, fontSize = 14.sp, color = Ink) }
                if (u.force) { Spacer(Modifier.height(8.dp)); Text("此版本为强制更新，安装完成前无法使用旧版。", fontSize = 13.sp, color = Red) }
                when (s) {
                    is AppUpdater.State.Downloading -> {
                        Spacer(Modifier.height(12.dp))
                        if (s.progress >= 0) LinearProgressIndicator(progress = { s.progress / 100f }, modifier = Modifier.fillMaxWidth(), color = Blue)
                        else LinearProgressIndicator(modifier = Modifier.fillMaxWidth(), color = Blue)
                        Spacer(Modifier.height(4.dp))
                        Text(if (s.progress >= 0) "正在下载 ${s.progress}%" else "正在下载 ${"%.1f".format(s.doneBytes / 1048576.0)} MB…", fontSize = 12.sp, color = Sub)
                    }
                    is AppUpdater.State.Failed -> { Spacer(Modifier.height(8.dp)); Text("下载失败：${s.message}", fontSize = 13.sp, color = Red) }
                    is AppUpdater.State.Ready -> { Spacer(Modifier.height(8.dp)); Text("下载完成。若没有弹出安装界面，请点“安装”；系统若要求允许安装，打开后再回来点一次。", fontSize = 12.sp, color = Sub) }
                    else -> if (ready != null) { Spacer(Modifier.height(8.dp)); Text("安装包已下载好，点“安装”即可。", fontSize = 12.sp, color = Sub) }
                }
            }
        },
        confirmButton = {
            Button(enabled = !busy, colors = ButtonDefaults.buttonColors(containerColor = Blue), onClick = {
                if (ready != null) AppUpdater.install(ctx, ready) else AppUpdater.download(ctx, u.url, u.versionCode, u.size)
            }) { Text(when { busy -> "下载中…"; ready != null -> "安装"; s is AppUpdater.State.Failed -> "重试"; else -> "立即更新" }) }
        },
        dismissButton = {
            if (u.force) TextButton(enabled = !busy, onClick = { AppUpdater.openInBrowser(ctx, u.url) }) { Text("浏览器下载", color = Sub) }
            else TextButton(enabled = !busy, onClick = { WsClient.dismissUpdate() }) { Text("稍后", color = Sub) }
        }
    )
}

@Composable
private fun DialerScreen(
    deviceId: String, online: Boolean, signal: WsClient.DeviceSignal? = null,
    onDigit: (String) -> Unit, onDelete: () -> Unit, onCall: () -> Unit,
    onSettings: () -> Unit, onWifi: () -> Unit
) {
    Column(Modifier.fillMaxSize().padding(top = 44.dp), horizontalAlignment = Alignment.CenterHorizontally) {
        // 顶栏
        Row(Modifier.fillMaxWidth().padding(horizontal = 20.dp, vertical = 8.dp), verticalAlignment = Alignment.CenterVertically) {
            CircleIcon("⚙") { onSettings() }
            Spacer(Modifier.weight(1f))
            PresencePill(online, signal)
            Spacer(Modifier.weight(1f))
            // 右上角是"给设备配 WiFi"的按钮，不是状态。以前用 📶 图标，和药丸里的 "Wi-Fi" 状态字看着重复，改成文字
            CircleLabel("配网") { onWifi() }
        }
        Spacer(Modifier.height(6.dp))
        Text("心声", fontSize = 22.sp, fontWeight = FontWeight.Bold, color = Blue)
        // 在线时这一行显示板子正在用的网络：Wi-Fi · 路由器名 / 4G · 运营商
        val net = netText(signal)
        Text(if (net != null) "设备网络：$net" else "远程语音对讲", fontSize = 12.sp, color = Sub)
        Spacer(Modifier.height(18.dp))
        // 号码
        Text(
            if (deviceId.isEmpty()) "输入设备 ID" else deviceId,
            fontSize = if (deviceId.isEmpty()) 22.sp else 40.sp,
            fontWeight = FontWeight.SemiBold,
            color = if (deviceId.isEmpty()) Sub else Ink
        )
        Spacer(Modifier.height(20.dp))
        // 拨号盘
        val rows = listOf(
            listOf("1" to "", "2" to "ABC", "3" to "DEF"),
            listOf("4" to "GHI", "5" to "JKL", "6" to "MNO"),
            listOf("7" to "PQRS", "8" to "TUV", "9" to "WXYZ"),
            listOf("*" to "", "0" to "+", "#" to "")
        )
        rows.forEach { row ->
            Row(horizontalArrangement = Arrangement.spacedBy(26.dp), modifier = Modifier.padding(vertical = 8.dp)) {
                row.forEach { (d, l) -> DialKey(d, l) { onDigit(d) } }
            }
        }
        Spacer(Modifier.weight(1f))
        // 呼叫 + 退格
        Row(Modifier.fillMaxWidth().padding(bottom = 40.dp), verticalAlignment = Alignment.CenterVertically) {
            Spacer(Modifier.weight(1f))
            Box(
                Modifier.size(74.dp).clip(CircleShape).background(Green).clickable { onCall() },
                contentAlignment = Alignment.Center
            ) { Text("📞", fontSize = 30.sp) }
            Box(Modifier.weight(1f), contentAlignment = Alignment.Center) {
                Text("⌫", fontSize = 24.sp, color = Ink, modifier = Modifier.clickable { onDelete() })
            }
        }
    }
}

@Composable
private fun DialKey(digit: String, letters: String, onClick: () -> Unit) {
    Box(
        Modifier.size(74.dp).clip(CircleShape).background(KeyFill).clickable { onClick() },
        contentAlignment = Alignment.Center
    ) {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Text(digit, fontSize = 30.sp, fontWeight = FontWeight.Normal, color = Ink)
            if (letters.isNotEmpty()) Text(letters, fontSize = 9.sp, color = Sub)
        }
    }
}

@Composable
private fun CircleIcon(glyph: String, onClick: () -> Unit) {
    Box(Modifier.size(42.dp).clip(CircleShape).background(Color.White).clickable { onClick() }, contentAlignment = Alignment.Center) {
        Text(glyph, fontSize = 18.sp)
    }
}

/** WiFi 列表行尾的小标签："当前" / "预存" / "已保存" */
@Composable
private fun Tag(text: String, color: Color) {
    Spacer(Modifier.width(6.dp))
    Text(text, fontSize = 10.sp, color = color,
        modifier = Modifier.clip(RoundedCornerShape(4.dp)).background(color.copy(alpha = 0.12f)).padding(horizontal = 5.dp, vertical = 1.dp))
}

/** 顶栏的文字圆钮（"配网"），和 CircleIcon 同尺寸 */
@Composable
private fun CircleLabel(label: String, onClick: () -> Unit) {
    Box(Modifier.size(42.dp).clip(CircleShape).background(Color.White).clickable { onClick() }, contentAlignment = Alignment.Center) {
        Text(label, fontSize = 12.sp, fontWeight = FontWeight.SemiBold, color = Blue)
    }
}

/**
 * 画中画小窗里的通话卡片：设备号 + 状态。小窗收不到触摸，所以这里没有按钮——
 * 挂断用系统给的远程按钮（点一下小窗弹出 ✕"挂断"），回全屏点两下小窗或点系统的"全屏"。
 */
@Composable
private fun PipCallScreen(deviceId: String, connected: Boolean, inCall: Boolean) {
    Column(
        Modifier.fillMaxSize().background(Color(0xFF1C1C1E)).padding(10.dp),
        horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.Center
    ) {
        Text("📞", fontSize = 22.sp)
        Spacer(Modifier.height(4.dp))
        Text(deviceId.ifEmpty { "心声" }, fontSize = 20.sp, fontWeight = FontWeight.Medium, color = Color.White)
        Spacer(Modifier.height(4.dp))
        Text(when { !inCall -> "已结束"; connected -> "通话中" ; else -> "正在呼叫…" }, fontSize = 12.sp, color = Color(0x99EBEBF5))
        if (inCall) { Spacer(Modifier.height(6.dp)); Text("点一下挂断 · 点两下回全屏", fontSize = 10.sp, color = Color(0x66EBEBF5), textAlign = TextAlign.Center) }
    }
}

@Composable
private fun PresencePill(online: Boolean, signal: WsClient.DeviceSignal? = null) {
    val c = if (online) Green else Red
    Row(
        Modifier.clip(RoundedCornerShape(20.dp)).background(c.copy(alpha = 0.12f)).padding(horizontal = 14.dp, vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Box(Modifier.size(8.dp).clip(CircleShape).background(c))
        Spacer(Modifier.width(8.dp))
        Text(if (online) "设备在线" else "不在线", fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = c)
        if (online && signal != null) {
            Spacer(Modifier.width(10.dp))
            SignalBars(level = signalBars(signal), color = c)
            Spacer(Modifier.width(4.dp))
            // 药丸里只放网络类型（Wi-Fi / 4G），名称放在标题下面那一行
            Text(netTypeLabel(signal.net) ?: "${signal.rssi}dBm", fontSize = 11.sp, color = c.copy(alpha = 0.8f))
            // 电池（v27 固件 + 板子焊了检测电阻才有）：图标 + 百分比，充电中加闪电
            val b = signal.battery
            if (b != null) {
                Spacer(Modifier.width(10.dp))
                Text(batteryText(b, signal.charging), fontSize = 11.sp, color = if (b <= 15 && !signal.charging) Red else c.copy(alpha = 0.8f))
            }
        }
    }
}

/** 电池文案："🔋85%"，充电中 "⚡85%"，低于 15% 用红色（调用方决定颜色） */
private fun batteryText(percent: Int, charging: Boolean): String = (if (charging) "⚡" else "🔋") + "$percent%"

/** "wifi" -> "Wi-Fi"，"4g" -> "4G"，其他 -> null */
private fun netTypeLabel(net: String?): String? = when (net) { "wifi" -> "Wi-Fi"; "4g" -> "4G"; else -> null }

/** 板子网络状态拼成一句："Wi-Fi · 家里路由器" / "4G · 中国移动"；没有类型信息（老固件）时给 null */
private fun netText(s: WsClient.DeviceSignal?): String? {
    if (s == null) return null
    val type = netTypeLabel(s.net) ?: return null
    val name = s.netName
    return if (name.isNullOrEmpty()) type else "$type · $name"
}

/** 信号格数：v25 固件自己按 WiFi/4G 门槛算好 level；老固件没有 level 时按 WiFi dBm 估 */
private fun signalBars(s: WsClient.DeviceSignal): Int = s.level ?: signalLevel(s.rssi)

/** WiFi 信号强度(dBm) -> 1~4 格 */
private fun signalLevel(rssi: Int): Int = when {
    rssi >= -55 -> 4
    rssi >= -65 -> 3
    rssi >= -75 -> 2
    else -> 1
}

/** 画出来的 4 格信号条，亮 level 格 */
@Composable
private fun SignalBars(level: Int, color: Color) {
    Row(verticalAlignment = Alignment.Bottom, horizontalArrangement = Arrangement.spacedBy(2.dp)) {
        for (i in 1..4) {
            Box(
                Modifier.width(3.dp).height((4 + i * 3).dp)
                    .clip(RoundedCornerShape(1.dp))
                    .background(if (i <= level) color else color.copy(alpha = 0.25f))
            )
        }
    }
}

@Composable
private fun InCallScreen(deviceId: String, connected: Boolean, netText: String? = null, onEnd: () -> Unit, onShrink: () -> Unit = {}) {
    var mic by remember { mutableStateOf(false) }                                   // true = 已静音
    var spk by remember { mutableStateOf(CallService.DEFAULT_SPEAKER_ON) }         // true = 免提(外放)
    var micVolume by remember { mutableStateOf(80f) }
    var speakerVolume by remember { mutableStateOf(50f) }
    Box(Modifier.fillMaxSize().background(Color(0xFF1C1C1E))) {
    // 左上角"缩小"（像微信通话页）：缩成小浮窗，切到别的 App 也在；点浮窗两下回来
    Row(
        Modifier.align(Alignment.TopStart).padding(start = 16.dp, top = 52.dp)
            .clip(RoundedCornerShape(16.dp)).background(Color(0x33FFFFFF)).clickable { onShrink() }
            .padding(horizontal = 12.dp, vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically
    ) { Text("⤡", fontSize = 14.sp, color = Color.White); Spacer(Modifier.width(4.dp)); Text("缩小", fontSize = 13.sp, color = Color.White) }
    Column(
        Modifier.fillMaxSize().padding(top = 96.dp, bottom = 46.dp),
        horizontalAlignment = Alignment.CenterHorizontally
    ) {
        Text(deviceId, fontSize = 34.sp, fontWeight = FontWeight.Medium, color = Color.White)
        Spacer(Modifier.height(10.dp))
        Text(if (connected) "通话中" else "正在呼叫…", fontSize = 16.sp, color = Color(0x99EBEBF5))
        if (netText != null) {
            // 板子这一通走的网络（Wi-Fi · 路由器名 / 4G · 运营商）
            Spacer(Modifier.height(6.dp))
            Text("设备网络：$netText", fontSize = 13.sp, color = Color(0x80EBEBF5))
        }
        Spacer(Modifier.weight(1f))

        // 通话中直接调设备两路音量：咪头（对方听到我们的）/ 喇叭（设备外放）
        Column(Modifier.fillMaxWidth().padding(horizontal = 36.dp)) {
            InCallVolume("🎙 设备咪头音量", micVolume, { micVolume = it }) { WsClient.sendVolume(deviceId, micVolume.toInt()) }
            Spacer(Modifier.height(6.dp))
            InCallVolume("🔊 设备喇叭音量", speakerVolume, { speakerVolume = it }) { WsClient.sendSpeakerVolume(deviceId, speakerVolume.toInt()) }
        }
        Spacer(Modifier.height(26.dp))

        Row(horizontalArrangement = Arrangement.spacedBy(34.dp)) {
            CallCtrl("🎤", if (mic) "已静音" else "静音", mic) { mic = !mic; CallService.instance?.setMicMuted(mic) }
            CallCtrl("🔊", if (spk) "免提" else "听筒", spk) { spk = !spk; CallService.instance?.setSpeakerOn(spk) }
        }
        Spacer(Modifier.height(30.dp))
        Box(
            Modifier.size(74.dp).clip(CircleShape).background(Red).clickable { onEnd() },
            contentAlignment = Alignment.Center
        ) { Text("📵", fontSize = 30.sp) }
    }
    }   // Box
}

/** 通话页深色底上的音量滑块，松手时才发送指令 */
@Composable
private fun InCallVolume(label: String, value: Float, onChange: (Float) -> Unit, onFinished: () -> Unit) {
    Column(Modifier.fillMaxWidth()) {
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(label, fontSize = 13.sp, color = Color(0xD9EBEBF5))
            Text("${value.toInt()}%", fontSize = 13.sp, color = Color.White, fontWeight = FontWeight.SemiBold)
        }
        Slider(
            value = value, onValueChange = onChange, valueRange = 0f..100f,
            onValueChangeFinished = onFinished,
            colors = SliderDefaults.colors(
                thumbColor = Color.White,
                activeTrackColor = Blue,
                inactiveTrackColor = Color(0x4DFFFFFF)
            )
        )
    }
}

@Composable
private fun CallCtrl(glyph: String, label: String, active: Boolean, onClick: () -> Unit) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Box(
            Modifier.size(64.dp).clip(CircleShape)
                .background(if (active) Color.White else Color(0x33FFFFFF)).clickable { onClick() },
            contentAlignment = Alignment.Center
        ) { Text(glyph, fontSize = 24.sp) }
        Spacer(Modifier.height(8.dp))
        Text(label, fontSize = 12.sp, color = Color(0xD9EBEBF5))
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun SettingsSheet(deviceId: String, signal: WsClient.DeviceSignal?, onDismiss: () -> Unit) {
    var volume by remember { mutableStateOf(80f) }
    var speakerVolume by remember { mutableStateOf(50f) }
    ModalBottomSheet(onDismissRequest = onDismiss, containerColor = Bg) {
        Column(Modifier.padding(24.dp).padding(bottom = 24.dp)) {
            Text("设备设置", fontSize = 20.sp, fontWeight = FontWeight.Bold, color = Ink)
            Text("设备 ID：$deviceId　　App 版本：${BuildConfig.VERSION_NAME}（${BuildConfig.VERSION_CODE}）", fontSize = 12.sp, color = Sub)
            // 板子当前网络：类型 · 名称 · 格数（离线 / 老固件没有类型信息时不显示）
            val net = netText(signal)
            if (signal != null && net != null) {
                Text("当前网络：$net（信号 ${signalBars(signal)} 格，${signal.rssi} dBm）", fontSize = 12.sp, color = Sub)
            } else {
                Text("当前网络：设备不在线", fontSize = 12.sp, color = Sub)
            }
            // 电池（板子没接电池 / 没焊检测电阻时固件不报，这里就不显示）
            if (signal != null && signal.battery != null) {
                val batt: Int = signal.battery
                val mv = signal.battMv
                val volt = if (mv != null) String.format("%.2f V · ", mv / 1000f) else ""
                Text("电池：$volt$batt%${if (signal.charging) "（充电中）" else ""}", fontSize = 12.sp,
                    color = if (batt <= 15 && !signal.charging) Red else Sub)
            }
            Spacer(Modifier.height(18.dp))

            Text("咪头音量  ${volume.toInt()}%", fontSize = 14.sp, color = Sub)
            Slider(
                value = volume, onValueChange = { volume = it }, valueRange = 0f..100f,
                onValueChangeFinished = { WsClient.sendVolume(deviceId, volume.toInt()) },
                thumb = {
                    Box(
                        Modifier.size(24.dp)
                            .shadow(3.dp, CircleShape)
                            .background(Color.White, CircleShape)
                    )
                },
                track = { state ->
                    val frac = (state.value / 100f).coerceIn(0f, 1f)
                    Box(
                        Modifier.fillMaxWidth().height(4.dp)
                            .clip(RoundedCornerShape(2.dp)).background(Color(0xFFD1D1D6))
                    ) {
                        Box(
                            Modifier.fillMaxWidth(frac).height(4.dp)
                                .clip(RoundedCornerShape(2.dp)).background(Blue)
                        )
                    }
                }
            )
            Spacer(Modifier.height(14.dp))

            Text("喇叭音量  ${speakerVolume.toInt()}%", fontSize = 14.sp, color = Sub)
            Slider(
                value = speakerVolume, onValueChange = { speakerVolume = it }, valueRange = 0f..100f,
                onValueChangeFinished = { WsClient.sendSpeakerVolume(deviceId, speakerVolume.toInt()) },
                thumb = {
                    Box(
                        Modifier.size(24.dp)
                            .shadow(3.dp, CircleShape)
                            .background(Color.White, CircleShape)
                    )
                },
                track = { state ->
                    val frac = (state.value / 100f).coerceIn(0f, 1f)
                    Box(
                        Modifier.fillMaxWidth().height(4.dp)
                            .clip(RoundedCornerShape(2.dp)).background(Color(0xFFD1D1D6))
                    ) {
                        Box(
                            Modifier.fillMaxWidth(frac).height(4.dp)
                                .clip(RoundedCornerShape(2.dp)).background(Blue)
                        )
                    }
                }
            )
            Spacer(Modifier.height(14.dp))

            // 联网方式：切 Wi-Fi = 只用 WiFi；切 4G = 4G 优先、没 4G 自动退 WiFi（v24 固件起）。当前在用的那个高亮
            Text("联网方式", fontSize = 14.sp, color = Sub)
            Spacer(Modifier.height(8.dp))
            val onWifi = signal?.net == "wifi"
            val on4g = signal?.net == "4g"
            val activeColors = ButtonDefaults.filledTonalButtonColors(containerColor = Blue.copy(alpha = 0.15f), contentColor = Blue)
            val idleColors = ButtonDefaults.filledTonalButtonColors()
            // 点了先弹框确认再发（客户 2026-09-15 要求）：切换会让设备重启重新联网，误点代价大
            var confirmMode by remember { mutableStateOf<String?>(null) }
            val ctx = LocalContext.current
            Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                FilledTonalButton(onClick = { if (onWifi) Toast.makeText(ctx, "设备已经在用 Wi-Fi", Toast.LENGTH_SHORT).show() else confirmMode = "wifi" },
                    modifier = Modifier.weight(1f), colors = if (onWifi) activeColors else idleColors) { Text(if (onWifi) "Wi-Fi（当前）" else "切换 Wi-Fi") }
                FilledTonalButton(onClick = { if (on4g) Toast.makeText(ctx, "设备已经在用 4G", Toast.LENGTH_SHORT).show() else confirmMode = "4g" },
                    modifier = Modifier.weight(1f), colors = if (on4g) activeColors else idleColors) { Text(if (on4g) "4G（当前）" else "切换 4G") }
            }
            confirmMode?.let { mode ->
                val toWifi = mode == "wifi"
                AlertDialog(
                    onDismissRequest = { confirmMode = null },
                    title = { Text(if (toWifi) "切换到 Wi-Fi？" else "切换到 4G？") },
                    text = {
                        Text(if (toWifi) "设备将只用 Wi-Fi 联网（4G 模块只保留接电话）。切换后设备会重启重新联网，大约离线 20 秒。"
                             else "设备将 4G 优先联网（有 4G 模块走 4G，没有才用 Wi-Fi）。切换后设备会重启重新联网，大约离线 20 秒。",
                            fontSize = 14.sp, color = Ink)
                    },
                    confirmButton = {
                        Button(colors = ButtonDefaults.buttonColors(containerColor = Blue), onClick = {
                            WsClient.sendSwitchNetwork(deviceId, mode); confirmMode = null
                            Toast.makeText(ctx, "已发送，设备正在切换…", Toast.LENGTH_SHORT).show()
                        }) { Text("确定切换") }
                    },
                    dismissButton = { TextButton(onClick = { confirmMode = null }) { Text("取消") } }
                )
            }
            // "复位（恢复出厂）"按钮已按客户要求（2026-09-15 20:02）去掉；服务器/板子仍支持 factory_reset 指令，后台可发
        }
    }
}
