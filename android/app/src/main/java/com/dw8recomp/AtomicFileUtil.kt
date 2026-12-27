package com.dw8recomp

import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.channels.FileChannel
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.nio.file.StandardOpenOption
import java.util.concurrent.atomic.AtomicLong

/**
 * Dual-policy 5-step atomic file helper (Phase A M1.4 / WP-A4 §7.2).
 *
 * Pure JVM compatible (zero android.* / org.json.* dependencies) so it can be
 * exercised directly by offline JVM unit tests as well as on Android API 29+.
 */
enum class AtomicPolicy {
    /** Full 5-step atomic write including single-fd .bak snapshot for recovery. */
    CRITICAL_DATA,

    /** Steps 1-3 + 5 only; NO .bak snapshot (prevents doubling large cache sizes). */
    REGENERABLE_CACHE
}

object AtomicFileUtil {
    private val tmpSeq = AtomicLong(0L)
    private const val MAX_CREATE_ATTEMPTS = 16

    private val FUSE_TOLERATED_ERRNO_NAMES = listOf(
        "einval",
        "invalid argument",
        "erofs",
        "read-only file system",
        "eacces",
        "permission denied",
        "ebadf",
        "bad file descriptor",
        "enotsup",
        "operation not supported",
        "not supported"
    )

    private fun processTag(): String {
        return (System.identityHashCode(this) and 0xFFFF).toString()
    }

    private fun uniqueTempFile(target: File): File {
        val parent = target.absoluteFile.parentFile ?: File(".")
        val pid = processTag()
        val tid = Thread.currentThread().id
        for (attempt in 0 until MAX_CREATE_ATTEMPTS) {
            val seq = tmpSeq.incrementAndGet()
            val candidate = File(parent, "${target.name}.$pid.$tid.$seq.tmp")
            if (!candidate.exists()) return candidate
        }
        return File(parent, "${target.name}.$pid.$tid.${System.nanoTime()}.tmp")
    }

    private fun isFuseToleratedSyncError(t: Throwable): Boolean {
        val msg = (t.message ?: "").lowercase()
        return FUSE_TOLERATED_ERRNO_NAMES.any { msg.contains(it) }
    }

    private fun isFatalIoError(t: Throwable): Boolean {
        val msg = (t.message ?: "").lowercase()
        return msg.contains("eio") ||
            msg.contains("input/output error") ||
            msg.contains("enospc") ||
            msg.contains("no space left")
    }

    /**
     * Best-effort parent directory sync matching the C FUSE tolerance contract:
     * tolerates EINVAL/EROFS/EACCES/EBADF/ENOTSUP; throws on EIO/ENOSPC.
     */
    fun syncParentDir(target: File, override: ((File) -> Unit)? = null) {
        val parent = target.absoluteFile.parentFile ?: File(".")
        if (override != null) {
            try {
                override(parent)
            } catch (e: IOException) {
                if (isFatalIoError(e) || !isFuseToleratedSyncError(e)) {
                    throw e
                }
            }
            return
        }
        try {
            FileChannel.open(parent.toPath(), StandardOpenOption.READ).use { ch ->
                ch.force(true)
            }
        } catch (e: IOException) {
            if (isFatalIoError(e)) throw e
            // Tolerate FUSE / sdcardfs / Windows directory sync restrictions.
        } catch (_: UnsupportedOperationException) {
            // Tolerate virtual FS without directory fsync.
        }
    }

    private fun createExclusiveTemp(target: File): File {
        for (attempt in 0 until MAX_CREATE_ATTEMPTS) {
            val tmp = uniqueTempFile(target)
            if (tmp.createNewFile()) {
                return tmp
            }
        }
        throw IOException("Failed to allocate unique temp file for ${target.absolutePath}")
    }

    private fun moveAtomicReplace(src: File, dst: File): Boolean {
        return try {
            Files.move(
                src.toPath(),
                dst.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE
            )
            true
        } catch (_: AtomicMoveNotSupportedException) {
            try {
                Files.move(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING)
                true
            } catch (_: IOException) {
                src.renameTo(dst)
            }
        } catch (_: IOException) {
            src.renameTo(dst)
        }
    }

    private fun snapshotExistingToBak(target: File, fsyncDirOverride: ((File) -> Unit)?): Boolean {
        if (!target.isFile || target.length() <= 0L) return true
        val parent = target.absoluteFile.parentFile ?: File(".")
        val bakFile = File(parent, "${target.name}.bak")
        val bakTmp = createExclusiveTemp(bakFile)
        return try {
            target.inputStream().use { input ->
                FileOutputStream(bakTmp).use { fos ->
                    val buf = ByteArray(32768)
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        fos.write(buf, 0, n)
                    }
                    fos.flush()
                    try {
                        fos.fd.sync()
                    } catch (e: IOException) {
                        if (isFatalIoError(e) || !isFuseToleratedSyncError(e)) throw e
                    }
                }
            }
            if (!moveAtomicReplace(bakTmp, bakFile)) {
                bakTmp.delete()
                return false
            }
            syncParentDir(bakFile, fsyncDirOverride)
            true
        } catch (_: Exception) {
            bakTmp.delete()
            false
        }
    }

    /**
     * 5-step atomic write. Returns true on success, false on failure (leaving target intact).
     */
    fun writeAtomic(
        target: File,
        data: ByteArray,
        policy: AtomicPolicy = AtomicPolicy.CRITICAL_DATA,
        keepBak: Boolean = true,
        fsyncDirOverride: ((File) -> Unit)? = null
    ): Boolean {
        val absTarget = target.absoluteFile
        val parent = absTarget.parentFile ?: File(".")
        if (!parent.exists() && !parent.mkdirs() && !parent.isDirectory) {
            return false
        }

        val tmp = try {
            createExclusiveTemp(absTarget)
        } catch (_: Exception) {
            return false
        }

        return try {
            // Steps 2 & 3: full write + fd.sync() + checked close
            FileOutputStream(tmp).use { fos ->
                if (data.isNotEmpty()) {
                    fos.write(data)
                }
                fos.flush()
                try {
                    fos.fd.sync()
                } catch (e: IOException) {
                    if (isFatalIoError(e) || !isFuseToleratedSyncError(e)) throw e
                }
            }

            // Step 4 (CRITICAL_DATA only): single-fd snapshot of existing target to <target>.bak
            if (policy == AtomicPolicy.CRITICAL_DATA && keepBak) {
                if (!snapshotExistingToBak(absTarget, fsyncDirOverride)) {
                    tmp.delete()
                    return false
                }
            }

            // Step 5: atomic rename + FUSE-tolerant parent dir sync
            if (!moveAtomicReplace(tmp, absTarget)) {
                tmp.delete()
                return false
            }
            syncParentDir(absTarget, fsyncDirOverride)
            true
        } catch (_: Exception) {
            tmp.delete()
            false
        }
    }

    fun writeAtomicText(
        target: File,
        text: String,
        policy: AtomicPolicy = AtomicPolicy.CRITICAL_DATA,
        keepBak: Boolean = true,
        fsyncDirOverride: ((File) -> Unit)? = null
    ): Boolean {
        return writeAtomic(target, text.toByteArray(Charsets.UTF_8), policy, keepBak, fsyncDirOverride)
    }

    private fun restoreWithoutOverwritingBak(target: File, data: ByteArray): Boolean {
        return writeAtomic(target, data, policy = AtomicPolicy.REGENERABLE_CACHE, keepBak = false)
    }

    /**
     * Read target bytes, falling back to <target>.bak if missing/0-byte/invalid.
     * On successful .bak fallback, restores target WITHOUT clobbering <target>.bak.
     */
    fun readWithBakFallback(
        target: File,
        validator: ((ByteArray) -> Boolean)? = null
    ): ByteArray? {
        val absTarget = target.absoluteFile
        if (absTarget.isFile && absTarget.length() > 0L) {
            try {
                val bytes = absTarget.readBytes()
                if (bytes.isNotEmpty() && (validator == null || validator(bytes))) {
                    return bytes
                }
            } catch (_: Exception) {
                // Fall through to .bak recovery.
            }
        }

        val bak = File(absTarget.parentFile ?: File("."), "${absTarget.name}.bak")
        if (!bak.isFile || bak.length() <= 0L) return null
        return try {
            val bakBytes = bak.readBytes()
            if (bakBytes.isEmpty() || (validator != null && !validator(bakBytes))) {
                return null
            }
            restoreWithoutOverwritingBak(absTarget, bakBytes)
            bakBytes
        } catch (_: Exception) {
            null
        }
    }

    fun readTextWithBakFallback(
        target: File,
        validator: ((String) -> Boolean)? = null
    ): String? {
        val byteValidator: ((ByteArray) -> Boolean)? = if (validator == null) {
            null
        } else {
            { bytes -> validator(String(bytes, Charsets.UTF_8)) }
        }
        val bytes = readWithBakFallback(target, byteValidator) ?: return null
        return String(bytes, Charsets.UTF_8)
    }

    private fun deleteRecursively(file: File): Boolean {
        if (file.isDirectory && !Files.isSymbolicLink(file.toPath())) {
            val children = file.listFiles() ?: emptyArray()
            for (child in children) {
                deleteRecursively(child)
            }
        }
        return file.delete()
    }

    /**
     * Remove orphan temp files (*.<pid>.<tid>.<seq>.tmp, legacy *.tmp) and
     * interrupted .staging_* directories recursively while preserving *.bak.
     */
    fun cleanupDir(dir: File): Int {
        if (!dir.isDirectory) return 0
        val entries = dir.listFiles() ?: return 0
        var removed = 0
        for (entry in entries) {
            val name = entry.name
            if (name.endsWith(".bak")) continue
            if (entry.isDirectory && name.startsWith(".staging_")) {
                if (deleteRecursively(entry)) removed++
            } else if (!entry.isDirectory && name.endsWith(".tmp")) {
                if (entry.delete()) removed++
            }
        }
        return removed
    }
}
