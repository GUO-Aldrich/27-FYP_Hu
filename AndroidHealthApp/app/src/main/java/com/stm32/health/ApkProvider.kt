package com.stm32.health

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.OpenableColumns
import java.io.File
import java.io.FileNotFoundException

/**
 * 向系统包安装器共享应用私有目录中的更新 APK。
 * 不依赖 AndroidX FileProvider，便于当前无 Gradle 依赖的命令行构建。
 */
class ApkProvider : ContentProvider() {

    private val apkFile: File?
        get() {
            val context = context ?: return null
            val directory = File(context.filesDir, UPDATES_DIR)
            return File(directory, APK_NAME)
        }

    override fun onCreate(): Boolean = true

    override fun getType(uri: Uri): String = APK_MIME_TYPE

    override fun query(
        uri: Uri,
        projection: Array<out String>?,
        selection: String?,
        selectionArgs: Array<out String>?,
        sortOrder: String?
    ): Cursor {
        val file = apkFile
        // 始终返回固定两列，再按调用方 projection 映射，避免列顺序/列数不一致
        // 导致 MatrixCursor.addRow 抛出 IllegalArgumentException。
        val defaultColumns = arrayOf(
            OpenableColumns.DISPLAY_NAME,
            OpenableColumns.SIZE
        )
        val requested = projection ?: defaultColumns
        val cursor = MatrixCursor(requested)
        if (file != null && file.isFile) {
            val row = Array<Any?>(requested.size) { index ->
                when (requested[index]) {
                    OpenableColumns.DISPLAY_NAME -> file.name
                    OpenableColumns.SIZE -> file.length()
                    else -> null
                }
            }
            cursor.addRow(row)
        }
        return cursor
    }

    override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
        if (mode != "r") {
            throw FileNotFoundException("仅支持只读访问")
        }

        val file = apkFile
        if (file == null || !file.isFile) {
            throw FileNotFoundException("更新包不存在")
        }

        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY)
    }

    override fun insert(uri: Uri, values: ContentValues?): Uri? = null

    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0

    override fun update(
        uri: Uri,
        values: ContentValues?,
        selection: String?,
        selectionArgs: Array<out String>?
    ): Int = 0

    companion object {
        const val UPDATES_DIR = "updates"
        const val APK_NAME = "update.apk"
        const val APK_MIME_TYPE = "application/vnd.android.package-archive"

        fun contentUri(packageName: String): Uri =
            Uri.parse("content://$packageName.apkprovider/$APK_NAME")
    }
}
