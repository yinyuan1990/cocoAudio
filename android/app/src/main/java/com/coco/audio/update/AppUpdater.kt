package com.coco.audio.update

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.provider.Settings
import android.util.Log
import androidx.core.content.FileProvider
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import okhttp3.OkHttpClient
import okhttp3.Request
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.util.concurrent.TimeUnit

/**
 * App 自更新：从服务器下载新版 APK（带进度）→ 拉起系统安装器。
 *
 * 流程：[UpdateDialog 点"立即更新"] → download() → 存到 <外部私有目录>/update/xinsheng-<versionCode>.apk
 *      → install()：Android 8+ 若还没允许本 App"安装未知应用"，先跳系统设置页让用户打开，回来再点一次"安装"。
 * 不走 DownloadManager：部分国产 ROM 会禁用它，OkHttp 自己下更稳，也复用了现有依赖。
 */
object AppUpdater {
    private const val TAG = "AppUpdater"

    sealed class State {
        object Idle : State()
        /** progress 0~100；服务器没给 Content-Length 时为 -1 */
        data class Downloading(val progress: Int, val doneBytes: Long, val totalBytes: Long) : State()
        data class Ready(val file: File) : State()
        data class Failed(val message: String) : State()
    }

    private val _state = MutableStateFlow<State>(State.Idle)
    val state: StateFlow<State> = _state

    private val scope = CoroutineScope(Dispatchers.IO + SupervisorJob())
    private var job: Job? = null
    private val client = OkHttpClient.Builder()
        .connectTimeout(20, TimeUnit.SECONDS)
        .readTimeout(60, TimeUnit.SECONDS)
        .build()

    private fun dir(ctx: Context): File = File(ctx.getExternalFilesDir(null) ?: ctx.filesDir, "update").apply { mkdirs() }
    private fun apkFile(ctx: Context, versionCode: Int) = File(dir(ctx), "xinsheng-$versionCode.apk")

    /** 之前已经完整下载过这一版就直接可装，不重复下 */
    fun existing(ctx: Context, versionCode: Int, expectedSize: Long?): File? {
        val f = apkFile(ctx, versionCode)
        if (!f.isFile || f.length() == 0L) return null
        if (expectedSize != null && expectedSize > 0 && f.length() != expectedSize) return null
        return f
    }

    fun download(ctx: Context, url: String, versionCode: Int, expectedSize: Long?) {
        if (_state.value is State.Downloading) return
        val app = ctx.applicationContext
        existing(app, versionCode, expectedSize)?.let { _state.value = State.Ready(it); install(app, it); return }
        val file = apkFile(app, versionCode)
        val tmp = File(file.path + ".part")
        job = scope.launch {
            _state.value = State.Downloading(0, 0, expectedSize ?: -1)
            try {
                // 清掉别的旧版本安装包，省空间
                dir(app).listFiles()?.forEach { if (it != file && it != tmp) it.delete() }
                val resp = client.newCall(Request.Builder().url(url).build()).execute()
                if (!resp.isSuccessful) throw IOException("服务器返回 HTTP ${resp.code}")
                val body = resp.body ?: throw IOException("服务器没有返回内容")
                val total = if (body.contentLength() > 0) body.contentLength() else (expectedSize ?: -1L)
                body.byteStream().use { input ->
                    FileOutputStream(tmp).use { out ->
                        val buf = ByteArray(64 * 1024)
                        var done = 0L
                        var lastPct = -2
                        var lastTick = 0L
                        while (true) {
                            val n = input.read(buf); if (n < 0) break
                            out.write(buf, 0, n); done += n
                            val pct = if (total > 0) (done * 100 / total).toInt().coerceIn(0, 100) else -1
                            val now = System.currentTimeMillis()
                            if (pct != lastPct || now - lastTick > 300) { lastPct = pct; lastTick = now; _state.value = State.Downloading(pct, done, total) }
                        }
                    }
                }
                if (total > 0 && tmp.length() != total) throw IOException("下载不完整（${tmp.length()}/$total 字节）")
                file.delete()
                if (!tmp.renameTo(file)) throw IOException("保存安装包失败")
                Log.i(TAG, "下载完成 ${file.path} ${file.length()} 字节")
                _state.value = State.Ready(file)
                install(app, file)
            } catch (e: Exception) {
                Log.w(TAG, "下载失败: ${e.message}", e)
                tmp.delete()
                _state.value = State.Failed(e.message ?: "下载失败")
            }
        }
    }

    /**
     * 拉起系统安装器。返回 false 表示先跳去了"允许安装未知应用"的设置页（用户打开后回到 App 再点"安装"）。
     */
    fun install(ctx: Context, file: File): Boolean {
        if (Build.VERSION.SDK_INT >= 26 && !ctx.packageManager.canRequestPackageInstalls()) {
            Log.i(TAG, "未允许安装未知应用，跳设置页")
            try {
                ctx.startActivity(Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:${ctx.packageName}"))
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            } catch (e: Exception) { Log.w(TAG, "打开安装权限设置失败: ${e.message}") }
            return false
        }
        return try {
            val uri = FileProvider.getUriForFile(ctx, "${ctx.packageName}.fileprovider", file)
            ctx.startActivity(Intent(Intent.ACTION_VIEW)
                .setDataAndType(uri, "application/vnd.android.package-archive")
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_GRANT_READ_URI_PERMISSION))
            true
        } catch (e: Exception) {
            Log.w(TAG, "拉起安装器失败: ${e.message}", e)
            _state.value = State.Failed("无法打开安装器：${e.message}")
            false
        }
    }

    /** 兜底：App 内下载/安装不成功时，用系统浏览器下载 */
    fun openInBrowser(ctx: Context, url: String) {
        try { ctx.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) }
        catch (e: Exception) { Log.w(TAG, "打开浏览器失败: ${e.message}") }
    }

    fun reset() { if (_state.value !is State.Downloading) _state.value = State.Idle }
}
