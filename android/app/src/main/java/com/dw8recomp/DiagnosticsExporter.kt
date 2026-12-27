package com.dw8recomp

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.Context
import android.os.Build
import android.os.Environment
import android.util.Log
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.PrintWriter
import java.io.StringWriter
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.Executors
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/**
 * DiagnosticsExporter:
 *  - API 30-guarded ApplicationExitInfo capture with persistent last_handled_exit_ts dedup
 *  - Streams REASON_CRASH_NATIVE Protobuf traceInputStream -> files/diagnostics/exit_<ts>.pb
 *    (text reasons -> files/diagnostics/exit_<ts>.txt)
 *  - Default UncaughtExceptionHandler capturing Kotlin/Java stack traces
 *  - Async diagnostics ZIP exporter -> /sdcard/Download/DW8_Diag_<ts>_<buildid>.zip
 *  - In-game "Mark Issue" helper -> files/diagnostics/marks/
 */
object DiagnosticsExporter {
    private const val TAG = "DW8Diag"
    private const val PREFS_NAME = "dw8_diagnostics"
    private const val KEY_LAST_EXIT_TS = "last_handled_exit_ts"
    private const val DIAG_SUBDIR = "diagnostics"
    private const val MARKS_SUBDIR = "marks"
    private const val MAX_EXIT_REASONS = 5
    private const val STREAM_BUF_BYTES = 16 * 1024

    private val ioExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "DW8_DiagExport").apply { isDaemon = true }
    }

    data class ExitEventSummary(
        val timestamp: Long,
        val reasonCode: Int,
        val reasonLabel: String,
        val description: String,
        val savedPath: String?
    )

    fun diagnosticsDir(context: Context): File {
        val dir = File(context.filesDir, DIAG_SUBDIR)
        if (!dir.exists()) {
            dir.mkdirs()
        }
        return dir
    }

    fun marksDir(context: Context): File {
        val dir = File(diagnosticsDir(context), MARKS_SUBDIR)
        if (!dir.exists()) {
            dir.mkdirs()
        }
        return dir
    }

    /**
     * Collect unseen process exit reasons (API 30+ guarded; minSdk=29 safe).
     * Persists last_handled_exit_ts so players are never nagged twice for the same exit.
     */
    fun collectHistoricalExitReasons(context: Context): List<ExitEventSummary> {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            return emptyList()
        }
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val lastHandledTs = prefs.getLong(KEY_LAST_EXIT_TS, 0L)
        val am = context.getSystemService(Context.ACTIVITY_SERVICE) as? ActivityManager
            ?: return emptyList()

        val reasons: List<ApplicationExitInfo> = try {
            am.getHistoricalProcessExitReasons(context.packageName, 0, MAX_EXIT_REASONS)
        } catch (t: Throwable) {
            Log.w(TAG, "getHistoricalProcessExitReasons failed", t)
            return emptyList()
        }

        val diagDir = diagnosticsDir(context)
        val out = ArrayList<ExitEventSummary>()
        var newestTs = lastHandledTs

        // Process oldest -> newest among unseen events
        val unseen = reasons.filter { it.timestamp > lastHandledTs }.sortedBy { it.timestamp }
        for (info in unseen) {
            if (info.timestamp > newestTs) {
                newestTs = info.timestamp
            }
            val label = when (info.reason) {
                ApplicationExitInfo.REASON_CRASH_NATIVE -> "CRASH_NATIVE"
                ApplicationExitInfo.REASON_ANR -> "ANR"
                ApplicationExitInfo.REASON_LOW_MEMORY -> "LOW_MEMORY"
                ApplicationExitInfo.REASON_CRASH -> "CRASH"
                else -> "OTHER_${info.reason}"
            }
            val desc = info.description ?: ""
            var savedFile: File? = null

            val interesting = info.reason == ApplicationExitInfo.REASON_CRASH_NATIVE ||
                info.reason == ApplicationExitInfo.REASON_ANR ||
                info.reason == ApplicationExitInfo.REASON_LOW_MEMORY ||
                info.reason == ApplicationExitInfo.REASON_CRASH

            if (interesting) {
                try {
                    val isNativePb = info.reason == ApplicationExitInfo.REASON_CRASH_NATIVE &&
                        Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
                    val target = File(
                        diagDir,
                        if (isNativePb) "exit_${info.timestamp}.pb" else "exit_${info.timestamp}.txt"
                    )
                    val traceStream = info.traceInputStream
                    if (traceStream != null) {
                        traceStream.use { input ->
                            BufferedOutputStream(FileOutputStream(target)).use { output ->
                                if (!isNativePb) {
                                    output.write(
                                        "reason=$label\ntimestamp=${info.timestamp}\nstatus=${info.status}\ndescription=$desc\n---\n"
                                            .toByteArray(Charsets.UTF_8)
                                    )
                                }
                                val buf = ByteArray(STREAM_BUF_BYTES)
                                while (true) {
                                    val n = input.read(buf)
                                    if (n <= 0) break
                                    output.write(buf, 0, n)
                                }
                            }
                        }
                    } else {
                        target.writeText(
                            "reason=$label\ntimestamp=${info.timestamp}\nstatus=${info.status}\n" +
                                "pss_kb=${info.pss}\nrss_kb=${info.rss}\ndescription=$desc\n",
                            Charsets.UTF_8
                        )
                    }
                    savedFile = target
                } catch (t: Throwable) {
                    Log.w(TAG, "Failed to save exit trace for ${info.timestamp}", t)
                }
            }

            if (interesting) {
                out.add(
                    ExitEventSummary(
                        timestamp = info.timestamp,
                        reasonCode = info.reason,
                        reasonLabel = label,
                        description = desc,
                        savedPath = savedFile?.absolutePath
                    )
                )
            }
        }

        if (newestTs > lastHandledTs) {
            prefs.edit().putLong(KEY_LAST_EXIT_TS, newestTs).apply()
        }
        return out
    }

    /**
     * Install default UncaughtExceptionHandler to persist Kotlin/Java crashes before chaining.
     */
    fun installUncaughtExceptionHandler(context: Context) {
        val appCtx = context.applicationContext
        val previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { thread, throwable ->
            try {
                val ts = System.currentTimeMillis()
                val file = File(diagnosticsDir(appCtx), "java_crash_${ts}.txt")
                val sw = StringWriter()
                throwable.printStackTrace(PrintWriter(sw))
                val body = buildString {
                    @Suppress("DEPRECATION")
                    val tid = thread.id
                    append("timestamp=").append(ts).append('\n')
                    append("thread=").append(thread.name).append(" (id=").append(tid).append(")\n")
                    append("device=").append(Build.MANUFACTURER).append(' ').append(Build.MODEL).append('\n')
                    append("sdk=").append(Build.VERSION.SDK_INT).append('\n')
                    append(sw.toString())
                }
                file.writeText(body, Charsets.UTF_8)
            } catch (_: Throwable) {
                // Never mask original exception
            } finally {
                previous?.uncaughtException(thread, throwable)
            }
        }
    }

    /**
     * Asynchronously export diagnostics bundle to /sdcard/Download/DW8_Diag_<ts>_<buildid>.zip
     * (falls back to app external Downloads directory if shared Download is not directly writable).
     */
    fun exportDiagnosticsZipAsync(
        context: Context,
        buildId: String,
        includeSave: Boolean = false,
        extraMetadataJson: String? = null,
        onComplete: (Result<File>) -> Unit
    ) {
        val appCtx = context.applicationContext
        val safeBuildId = (buildId.ifBlank { "unknown" }).replace(Regex("[^A-Za-z0-9._-]"), "_")
        ioExecutor.execute {
            val result = runCatching {
                val stamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
                val fileName = "DW8_Diag_${stamp}_${safeBuildId}.zip"
                val primaryDir = File("/sdcard/Download")
                val targetDir = if (primaryDir.exists() && primaryDir.canWrite()) {
                    primaryDir
                } else {
                    appCtx.getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS) ?: appCtx.filesDir
                }
                if (!targetDir.exists()) {
                    targetDir.mkdirs()
                }
                val zipFile = File(targetDir, fileName)
                val diagDir = diagnosticsDir(appCtx)

                ZipOutputStream(BufferedOutputStream(FileOutputStream(zipFile))).use { zos ->
                    // 1. Everything inside files/diagnostics/
                    addDirectoryToZip(zos, diagDir, "diagnostics/")

                    // 2. Config file if present
                    val cfgFile = File(appCtx.filesDir, "dw8_config.ini")
                    if (cfgFile.isFile) {
                        addFileToZip(zos, cfgFile, "dw8_config.ini")
                    }

                    // 3. Optional save.dat
                    if (includeSave) {
                        val saveFile = File(appCtx.filesDir, "save.dat")
                        if (saveFile.isFile) {
                            addFileToZip(zos, saveFile, "save.dat")
                        }
                    }

                    // 4. Metadata summary
                    val meta = extraMetadataJson ?: buildString {
                        append("{\n")
                        append("  \"build_id\": \"").append(safeBuildId).append("\",\n")
                        append("  \"manufacturer\": \"").append(Build.MANUFACTURER).append("\",\n")
                        append("  \"model\": \"").append(Build.MODEL).append("\",\n")
                        append("  \"sdk_int\": ").append(Build.VERSION.SDK_INT).append(",\n")
                        append("  \"export_ts\": ").append(System.currentTimeMillis()).append("\n")
                        append("}\n")
                    }
                    zos.putNextEntry(ZipEntry("meta.json"))
                    zos.write(meta.toByteArray(Charsets.UTF_8))
                    zos.closeEntry()
                }
                zipFile
            }
            onComplete(result)
        }
    }

    /**
     * Save an in-game issue marker snapshot (PNG + state JSON + note) under files/diagnostics/marks/.
     */
    fun markIssue(
        context: Context,
        note: String,
        stateJson: String? = null,
        pngBytes: ByteArray? = null
    ): File {
        val ts = System.currentTimeMillis()
        val markDir = File(marksDir(context), "mark_${ts}")
        markDir.mkdirs()

        File(markDir, "note.txt").writeText(
            "timestamp=$ts\nnote=$note\n",
            Charsets.UTF_8
        )
        if (!stateJson.isNullOrEmpty()) {
            File(markDir, "state.json").writeText(stateJson, Charsets.UTF_8)
        }
        if (pngBytes != null && pngBytes.isNotEmpty()) {
            File(markDir, "frame.png").writeBytes(pngBytes)
        }
        return markDir
    }

    private fun addDirectoryToZip(zos: ZipOutputStream, dir: File, prefix: String) {
        val children = dir.listFiles() ?: return
        for (child in children) {
            if (child.isDirectory) {
                addDirectoryToZip(zos, child, "$prefix${child.name}/")
            } else if (child.isFile) {
                addFileToZip(zos, child, "$prefix${child.name}")
            }
        }
    }

    private fun addFileToZip(zos: ZipOutputStream, file: File, entryName: String) {
        val buf = ByteArray(STREAM_BUF_BYTES)
        zos.putNextEntry(ZipEntry(entryName))
        BufferedInputStream(FileInputStream(file)).use { input ->
            while (true) {
                val n = input.read(buf)
                if (n <= 0) break
                zos.write(buf, 0, n)
            }
        }
        zos.closeEntry()
    }
}
