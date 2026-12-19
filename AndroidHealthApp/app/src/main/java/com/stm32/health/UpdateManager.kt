package com.stm32.health

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.view.Gravity
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicBoolean

object UpdateManager {

    private const val CONNECT_TIMEOUT_MS = 4000
    private const val READ_TIMEOUT_MS = 8000

    data class UpdateInfo(
        val versionCode: Int,
        val versionName: String,
        val apkUrl: String,
        val notes: String,
        val sha256: String,
        val apkSize: Long
    )

    fun normalizeServerUrl(input: String?): String? {
        val raw = input?.trim().orEmpty()
        if (raw.isEmpty()) return null

        val withScheme = when {
            raw.startsWith("http://", ignoreCase = true) ||
                raw.startsWith("https://", ignoreCase = true) -> raw
            else -> "http://$raw"
        }

        return try {
            val uri = Uri.parse(withScheme)
            val host = uri.host?.trim().orEmpty()
            if (host.isEmpty()) return null

            val portSuffix = if (uri.port > 0) ":${uri.port}" else ""
            "${uri.scheme ?: "http"}://$host$portSuffix"
        } catch (_: Exception) {
            null
        }
    }

    @Suppress("DEPRECATION")
    fun currentVersionCode(activity: Activity): Int {
        return try {
            val packageInfo = activity.packageManager.getPackageInfo(activity.packageName, 0)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                packageInfo.longVersionCode.toInt()
            } else {
                packageInfo.versionCode
            }
        } catch (_: Exception) {
            1
        }
    }

    fun currentVersionName(activity: Activity): String {
        return try {
            activity.packageManager.getPackageInfo(activity.packageName, 0).versionName ?: "1.0"
        } catch (_: Exception) {
            "1.0"
        }
    }

    fun checkForUpdate(activity: Activity, serverUrl: String?, manual: Boolean) {
        val base = normalizeServerUrl(serverUrl)
        if (base == null) {
            if (manual) {
                Toast.makeText(activity, "请先填写正确的调试服务器地址", Toast.LENGTH_SHORT).show()
            }
            return
        }

        Thread {
            val result = runCatching { fetchUpdateInfo(base) }

            activity.runOnUiThread {
                if (activity.isFinishing) return@runOnUiThread

                result.onSuccess { info ->
                    val currentCode = currentVersionCode(activity)
                    if (info.versionCode > currentCode) {
                        showUpdateDialog(activity, base, info)
                    } else if (manual) {
                        Toast.makeText(
                            activity,
                            "当前已是最新版本（${currentVersionName(activity)} / $currentCode）",
                            Toast.LENGTH_LONG
                        ).show()
                    }
                }

                result.onFailure { error ->
                    if (manual) {
                        Toast.makeText(
                            activity,
                            "检查更新失败：${error.message ?: "无法连接服务器"}",
                            Toast.LENGTH_LONG
                        ).show()
                    }
                }
            }
        }.start()
    }

    fun isUiServerReachable(serverUrl: String?): Boolean {
        val base = normalizeServerUrl(serverUrl) ?: return false

        var connection: HttpURLConnection? = null
        return try {
            connection = (URL("$base/api/info").openConnection() as HttpURLConnection).apply {
                connectTimeout = CONNECT_TIMEOUT_MS
                readTimeout = CONNECT_TIMEOUT_MS
                requestMethod = "GET"
            }
            connection.responseCode in 200..299
        } catch (_: Exception) {
            false
        } finally {
            connection?.disconnect()
        }
    }

    private fun fetchUpdateInfo(base: String): UpdateInfo {
        val connection = (URL("$base/update.json").openConnection() as HttpURLConnection).apply {
            connectTimeout = CONNECT_TIMEOUT_MS
            readTimeout = READ_TIMEOUT_MS
            requestMethod = "GET"
            setRequestProperty("Accept", "application/json")
            setRequestProperty("Cache-Control", "no-cache")
        }

        try {
            val code = connection.responseCode
            if (code !in 200..299) {
                throw IOException("HTTP $code")
            }

            val body = connection.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
            val json = JSONObject(body)

            if (!json.optBoolean("available", true)) {
                throw IOException(json.optString("message", "服务器暂无 APK"))
            }

            val apkUrl = json.optString("apkUrl", "/app-debug.apk")
            if (apkUrl.isBlank()) throw IOException("更新信息缺少 apkUrl")

            return UpdateInfo(
                versionCode = json.getInt("versionCode"),
                versionName = json.optString("versionName", json.optString("versionCode", "?")),
                apkUrl = apkUrl,
                notes = json.optString("notes", "修复问题并优化稳定性。"),
                sha256 = json.optString("sha256", "").trim().lowercase(),
                apkSize = json.optLong("apkSize", -1L)
            )
        } finally {
            connection.disconnect()
        }
    }

    private fun showUpdateDialog(activity: Activity, base: String, info: UpdateInfo) {
        if (activity.isFinishing) return

        val message = buildString {
            append("发现新版本：").append(info.versionName)
            append("（versionCode ").append(info.versionCode).append("）\n\n")
            append(info.notes.ifBlank { "修复问题并优化稳定性。" })
            if (info.apkSize > 0) {
                append("\n\n安装包大小：").append(humanSize(info.apkSize))
            }
            append("\n下载完成后会拉起系统安装器。")
        }

        AlertDialog.Builder(activity)
            .setTitle("App 更新")
            .setMessage(message)
            .setPositiveButton("下载并安装") { _, _ ->
                downloadApk(activity, base, info)
            }
            .setNegativeButton("稍后", null)
            .show()
    }

    private fun downloadApk(activity: Activity, base: String, info: UpdateInfo) {
        val padding = (18 * activity.resources.displayMetrics.density).toInt()
        val container = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(padding, padding / 2, padding, 0)
        }

        val statusText = TextView(activity).apply {
            text = "正在连接服务器…"
            textSize = 14f
        }

        val progressBar = ProgressBar(
            activity,
            null,
            android.R.attr.progressBarStyleHorizontal
        ).apply {
            max = 100
            progress = 0
            val params = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            )
            params.topMargin = padding
            layoutParams = params
        }

        container.addView(statusText)
        container.addView(progressBar)

        val dialog = AlertDialog.Builder(activity)
            .setTitle("下载更新 ${info.versionName}")
            .setView(container)
            .setCancelable(true)
            .setNegativeButton("取消下载", null)
            .create()

        val cancelled = AtomicBoolean(false)
        var connection: HttpURLConnection? = null

        dialog.setOnCancelListener {
            cancelled.set(true)
            connection?.disconnect()
        }

        dialog.show()

        Thread {
            val targetFile = File(
                File(activity.filesDir, ApkProvider.UPDATES_DIR),
                ApkProvider.APK_NAME
            )
            val tempFile = File(targetFile.parentFile, "${ApkProvider.APK_NAME}.part")
            targetFile.parentFile?.mkdirs()

            try {
                val apkUrl = URL(URL("$base/"), info.apkUrl)
                val conn = (apkUrl.openConnection() as HttpURLConnection).apply {
                    connectTimeout = CONNECT_TIMEOUT_MS
                    readTimeout = 30000
                    requestMethod = "GET"
                    setRequestProperty("Cache-Control", "no-cache")
                }
                connection = conn

                val responseCode = conn.responseCode
                if (responseCode !in 200..299) {
                    throw IOException("下载失败：HTTP $responseCode")
                }

                val contentLength = conn.contentLength.toLong()
                val total = contentLength.takeIf { it > 0 }
                    ?: info.apkSize.takeIf { it > 0 }
                    ?: -1L
                var lastPercent = -1

                conn.inputStream.use { input ->
                    FileOutputStream(tempFile).use { output ->
                        val buffer = ByteArray(32 * 1024)
                        var downloaded = 0L

                        while (true) {
                            if (cancelled.get()) {
                                throw IOException("下载已取消")
                            }

                            val count = input.read(buffer)
                            if (count < 0) break
                            if (count == 0) continue

                            output.write(buffer, 0, count)
                            downloaded += count

                            val percent = if (total > 0) {
                                (downloaded * 100 / total).toInt().coerceIn(0, 100)
                            } else {
                                -1
                            }

                            if (percent != lastPercent) {
                                lastPercent = percent
                                activity.runOnUiThread {
                                    if (!dialog.isShowing) return@runOnUiThread
                                    if (percent >= 0) {
                                        progressBar.progress = percent
                                        statusText.text = "已下载 $percent%（${humanSize(downloaded)}）"
                                    } else {
                                        progressBar.isIndeterminate = true
                                        statusText.text = "已下载 ${humanSize(downloaded)}"
                                    }
                                }
                            }
                        }

                        output.flush()
                    }
                }

                if (cancelled.get()) return@Thread

                if (info.sha256.isNotBlank()) {
                    activity.runOnUiThread {
                        statusText.text = "正在校验安装包…"
                        progressBar.isIndeterminate = true
                    }
                    val actualSha = sha256(tempFile)
                    if (!actualSha.equals(info.sha256, ignoreCase = true)) {
                        tempFile.delete()
                        throw IOException("安装包 SHA256 校验失败")
                    }
                }

                if (targetFile.exists()) targetFile.delete()
                if (!tempFile.renameTo(targetFile)) {
                    throw IOException("无法保存安装包")
                }

                activity.runOnUiThread {
                    if (activity.isFinishing) return@runOnUiThread
                    dialog.dismiss()
                    showInstallDialog(activity)
                }
            } catch (error: Exception) {
                tempFile.delete()
                activity.runOnUiThread {
                    if (activity.isFinishing) return@runOnUiThread
                    dialog.dismiss()
                    if (!cancelled.get()) {
                        Toast.makeText(
                            activity,
                            "下载失败：${error.message ?: "网络错误"}",
                            Toast.LENGTH_LONG
                        ).show()
                    }
                }
            } finally {
                connection?.disconnect()
            }
        }.start()
    }

    private fun showInstallDialog(activity: Activity) {
        if (activity.isFinishing) return

        val dialog = AlertDialog.Builder(activity)
            .setTitle("下载完成")
            .setMessage("安装包已保存。点击“立即安装”，并按系统提示允许安装未知来源应用。")
            .setPositiveButton("立即安装", null)
            .setNegativeButton("关闭", null)
            .create()

        dialog.show()

        // 覆盖默认点击行为：没有安装权限时保留弹窗，用户从设置返回后可再次点击。
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
            if (ensureInstallPermission(activity)) {
                installDownloadedApk(activity)
                dialog.dismiss()
            }
        }
    }

    private fun ensureInstallPermission(activity: Activity): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return true
        if (activity.packageManager.canRequestPackageInstalls()) return true

        return try {
            val intent = Intent(
                android.provider.Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:${activity.packageName}")
            ).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            activity.startActivity(intent)
            Toast.makeText(activity, "请先允许当前 App 安装应用，然后返回再次点击安装", Toast.LENGTH_LONG).show()
            false
        } catch (_: Exception) {
            Toast.makeText(activity, "无法打开安装权限设置页", Toast.LENGTH_LONG).show()
            false
        }
    }

    private fun installDownloadedApk(activity: Activity) {
        val file = File(
            File(activity.filesDir, ApkProvider.UPDATES_DIR),
            ApkProvider.APK_NAME
        )

        if (!file.isFile) {
            Toast.makeText(activity, "安装包不存在，请重新下载", Toast.LENGTH_SHORT).show()
            return
        }

        val uri = ApkProvider.contentUri(activity.packageName)
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, ApkProvider.APK_MIME_TYPE)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }

        try {
            val activities = activity.packageManager.queryIntentActivities(intent, 0)
            for (resolveInfo in activities) {
                activity.grantUriPermission(
                    resolveInfo.activityInfo.packageName,
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            }
            activity.startActivity(intent)
        } catch (_: Exception) {
            Toast.makeText(activity, "系统安装器启动失败", Toast.LENGTH_LONG).show()
        }
    }

    private fun sha256(file: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buffer = ByteArray(32 * 1024)
            while (true) {
                val count = input.read(buffer)
                if (count < 0) break
                if (count > 0) digest.update(buffer, 0, count)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    private fun humanSize(bytes: Long): String {
        if (bytes < 1024L) return "$bytes B"
        val kb = bytes / 1024.0
        if (kb < 1024.0) return "%.1f KB".format(kb)
        return "%.2f MB".format(kb / 1024.0)
    }
}
