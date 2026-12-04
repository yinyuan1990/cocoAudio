package com.coco.audio.net

import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import okio.ByteString.Companion.toByteString
import org.json.JSONObject
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 心声 WebSocket 客户端（单例）。连接心声服务器，收发 JSON 信令与二进制语音。
 */
object WsClient {
    const val SERVER_URL = "ws://47.112.149.119:40000"
    private const val TAG = "WsClient"

    sealed class Conn { object Disconnected : Conn(); object Connecting : Conn(); object Connected : Conn() }
    sealed class Call { object Idle : Call(); object Calling : Call(); object InCall : Call(); data class Ended(val reason: String) : Call() }

    private val _conn = MutableStateFlow<Conn>(Conn.Disconnected)
    val conn: StateFlow<Conn> = _conn
    private val _call = MutableStateFlow<Call>(Call.Idle)
    val call: StateFlow<Call> = _call
    private val _deviceOnline = MutableStateFlow<Pair<String, Boolean>?>(null)
    val deviceOnline: StateFlow<Pair<String, Boolean>?> = _deviceOnline
    private val _wifiList = MutableStateFlow<List<JSONObject>>(emptyList())
    val wifiList: StateFlow<List<JSONObject>> = _wifiList
    /**
     * 板子扫描结果附带的信息（v28.8 固件起；v28.9 起带密码）：现在连着的 WiFi 名、固件预存名+密码、记住的几组名+密码；
     * 老固件没有这些字段就都为空。密码用来在配网时自动填上。
     */
    data class Known(val ssid: String, val pass: String?)
    data class WifiMeta(val current: String?, val preset: String?, val presetPass: String?, val saved: List<Known>, val error: String?) {
        /** 板子里存过这个 WiFi 的密码就给出来（预存优先） */
        fun passOf(ssid: String): String? = if (ssid == preset) presetPass else saved.firstOrNull { it.ssid == ssid }?.pass
        fun isKnown(ssid: String) = ssid == preset || saved.any { it.ssid == ssid }
    }
    private val _wifiMeta = MutableStateFlow<WifiMeta?>(null)
    val wifiMeta: StateFlow<WifiMeta?> = _wifiMeta
    /**
     * 设备（板子，不是手机）当前的网络状态，由设备心跳经服务器 device_signal 转发：
     * rssi = 信号 dBm；net = "wifi"/"4g"；netName = WiFi 名 / 运营商（v25 固件起）；
     * level = 板子按自己网络门槛算好的 1~4 格（0 = 无信号）；netMode = "auto"(4G 优先)/"wifi"(App 手动指定只用 WiFi)
     * battery = 电量 0~100（v27 固件 + 板子焊了检测电阻才有，否则 null 不显示）；battMv = 电池电压 mV；charging = 板子判断在充电
     */
    data class DeviceSignal(
        val deviceId: String, val rssi: Int, val net: String?, val netName: String?, val level: Int?, val netMode: String?,
        val battery: Int? = null, val battMv: Int? = null, val charging: Boolean = false
    )
    private val _deviceSignal = MutableStateFlow<DeviceSignal?>(null)
    val deviceSignal: StateFlow<DeviceSignal?> = _deviceSignal
    /**
     * 服务器下发的 App 新版本（连接时服务器按我们上报的 version_code 比对，只在需要更新时才发 app_update；后台改配置也会立刻推）。
     * force = 本机版本低于后台设的"最低允许版本号"：弹不可关闭的更新框，不更新不能用。
     */
    data class AppUpdate(val versionCode: Int, val versionName: String, val url: String, val notes: String, val force: Boolean, val size: Long?)
    private val _appUpdate = MutableStateFlow<AppUpdate?>(null)
    val appUpdate: StateFlow<AppUpdate?> = _appUpdate
    /** 非强制更新点了"稍后"：本次运行不再提示（下次启动重连时服务器会再发） */
    fun dismissUpdate() { _appUpdate.value = null }

    var onAudioReceived: ((ByteArray) -> Unit)? = null

    private val client = OkHttpClient.Builder().pingInterval(15, TimeUnit.SECONDS).build()
    private var ws: WebSocket? = null
    private val userClosed = AtomicBoolean(false)
    private var activeDeviceId: String? = null
    private val scope = CoroutineScope(Dispatchers.IO + SupervisorJob())

    fun isOnline() = _conn.value is Conn.Connected
    fun isInCall() = _call.value is Call.Calling || _call.value is Call.InCall

    fun connect() {
        userClosed.set(false)
        if (isOnline()) return
        _conn.value = Conn.Connecting
        ws?.cancel()
        ws = client.newWebSocket(Request.Builder().url(SERVER_URL).build(), listener)
    }

    fun ensureConnected() { if (!isOnline()) connect() }

    private fun sendJson(build: JSONObject.() -> Unit): Boolean {
        val w = ws ?: return false
        return w.send(JSONObject().apply(build).toString())
    }

    fun checkDeviceStatus(id: String) { if (id.isEmpty()) return; sendJson { put("type", "check_device_status"); put("device_id", id) } }
    /** 发起呼叫；已在呼叫/通话中则忽略（防止连点呼叫键几十毫秒内发出多个 call_request 把刚接通的一通拆掉） */
    fun callDevice(id: String) {
        if (isInCall()) { Log.w(TAG, "已在呼叫/通话中，忽略重复呼叫 $id"); return }
        if (sendJson { put("type", "call_request"); put("device_id", id) }) {
            activeDeviceId = id; _call.value = Call.Calling
        }
    }
    fun endCall() { sendJson { put("type", "call_end") }; activeDeviceId = null; _call.value = Call.Idle }
    /** 开始新一通前清掉上一通的残留状态（避免 StateFlow 重放 Ended 导致新服务被立刻结束） */
    fun resetCall() { _call.value = Call.Idle }
    fun requestWifiScan(id: String) { sendJson { put("type", "wifi_scan"); put("device_id", id) } }
    fun sendWifiConfig(id: String, ssid: String, pass: String) { sendJson { put("type", "wifi_config"); put("device_id", id); put("ssid", ssid); put("password", pass) } }
    fun sendVolume(id: String, v: Int) { sendJson { put("type", "set_volume"); put("device_id", id); put("volume", v) } }
    fun sendSpeakerVolume(id: String, v: Int) { sendJson { put("type", "set_speaker_volume"); put("device_id", id); put("volume", v) } }
    fun sendFactoryReset(id: String) { sendJson { put("type", "factory_reset"); put("device_id", id) } }
    fun sendSwitchNetwork(id: String, mode: String) { sendJson { put("type", "switch_network"); put("device_id", id); put("mode", mode) } }
    fun clearWifiList() { _wifiList.value = emptyList(); _wifiMeta.value = null }

    fun sendAudio(data: ByteArray) { ws?.takeIf { isOnline() }?.send(data.toByteString(0, data.size)) }

    fun disconnect() { userClosed.set(true); ws?.close(1000, "quit"); ws = null; _conn.value = Conn.Disconnected }

    private val listener = object : WebSocketListener() {
        override fun onOpen(webSocket: WebSocket, response: Response) {
            _conn.value = Conn.Connected
            // 带上平台与版本，服务器日志里可区分 Android / iOS；version_code 给服务器判断要不要提示更新
            webSocket.send(JSONObject().put("type", "connect_app").put("platform", "android")
                .put("version", com.coco.audio.BuildConfig.VERSION_NAME).put("version_code", com.coco.audio.BuildConfig.VERSION_CODE)
                .put("os", "Android ${android.os.Build.VERSION.RELEASE}").toString())
            Log.i(TAG, "WebSocket 已连接 $SERVER_URL")
        }
        override fun onMessage(webSocket: WebSocket, text: String) {
            Log.d(TAG, "收到信令: $text")
            val json = try { JSONObject(text) } catch (e: Exception) { return }
            when (json.optString("type")) {
                "device_status" -> _deviceOnline.value = json.optString("device_id") to json.optBoolean("online")
                "device_online" -> _deviceOnline.value = json.optString("device_id") to true
                "device_offline" -> _deviceOnline.value = json.optString("device_id") to false
                "device_signal" -> _deviceSignal.value = DeviceSignal(
                    deviceId = json.optString("device_id"),
                    rssi = json.optInt("rssi"),
                    net = optStr(json, "net"),
                    netName = optStr(json, "net_name"),
                    level = optInt(json, "level"),
                    netMode = optStr(json, "net_mode"),
                    battery = optInt(json, "battery"),
                    battMv = optInt(json, "batt_mv"),
                    charging = json.optBoolean("charging", false)
                )
                "app_update" -> {
                    // 只认比自己新的版本（服务器已判过，这里再兜底一次，防止后台填错把同版本也弹出来）
                    val code = json.optInt("version_code")
                    if (code > com.coco.audio.BuildConfig.VERSION_CODE && json.optBoolean("update", true)) {
                        _appUpdate.value = AppUpdate(
                            versionCode = code,
                            versionName = optStr(json, "version_name") ?: code.toString(),
                            url = json.optString("url"),
                            notes = optStr(json, "notes") ?: "",
                            force = json.optBoolean("force", false),
                            size = if (!json.has("size") || json.isNull("size")) null else json.optLong("size")
                        )
                        Log.i(TAG, "服务器提示更新到 $code force=${json.optBoolean("force")}")
                    }
                }
                "call_connected" -> _call.value = Call.InCall
                "call_ended" -> _call.value = Call.Ended("已结束")
                "call_result" -> if (!json.optBoolean("success", true)) { _call.value = Call.Ended(json.optString("error", "呼叫失败")) }
                "wifi_list" -> {
                    val arr = json.optJSONArray("data")
                    val list = ArrayList<JSONObject>()
                    if (arr != null) for (i in 0 until arr.length()) list.add(arr.getJSONObject(i))
                    val sv = json.optJSONArray("saved")
                    val saved = ArrayList<Known>()
                    if (sv != null) for (i in 0 until sv.length()) {
                        val o = sv.optJSONObject(i)
                        if (o != null) optStr(o, "ssid")?.let { saved.add(Known(it, optStr(o, "pass"))) }   // v28.9：{ssid, pass}
                        else sv.optString(i).takeIf { it.isNotEmpty() }?.let { saved.add(Known(it, null)) }  // v28.8：纯字符串
                    }
                    _wifiMeta.value = WifiMeta(optStr(json, "current"), optStr(json, "preset"), optStr(json, "preset_pass"), saved, optStr(json, "error"))
                    _wifiList.value = list
                }
            }
        }
        override fun onMessage(webSocket: WebSocket, bytes: ByteString) { onAudioReceived?.invoke(bytes.toByteArray()) }
        override fun onClosed(webSocket: WebSocket, code: Int, reason: String) { Log.w(TAG, "连接关闭 code=$code $reason"); handleClose() }
        override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) { Log.w(TAG, "连接失败: ${t.message}"); handleClose() }
    }

    /** JSON 里的字符串字段：缺失 / null / 空串都当 null（org.json 的 optString 会把 null 变成 "null" 字符串） */
    private fun optStr(json: JSONObject, key: String): String? =
        if (!json.has(key) || json.isNull(key)) null else json.optString(key).takeIf { it.isNotEmpty() }
    private fun optInt(json: JSONObject, key: String): Int? =
        if (!json.has(key) || json.isNull(key)) null else json.optInt(key)

    private fun handleClose() {
        ws = null
        if (userClosed.get()) { _conn.value = Conn.Disconnected }
        else { _conn.value = Conn.Disconnected /* 简化：交由 UI 触发重连 */ }
    }
}
