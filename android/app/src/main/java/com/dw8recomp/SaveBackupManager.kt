package com.dw8recomp

import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.security.MessageDigest
import java.time.Instant
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.Locale

/**
 * 10-slot FIFO rolling + 7-day calendar daily_snapshots SHA-256 save backup
 * time machine (Phase A M1.4 / WP-A4 §7.3, D-05).
 *
 * Pure JVM compatible (zero android.* / org.json.* dependencies) so the core
 * state machine runs identically in offline JVM tests and Android API 29+.
 */
data class BackupFileMeta(
    val name: String,
    val size: Long,
    val sha256: String
)

data class BackupSlotMeta(
    val slotId: String,
    val day: String,
    val reason: String,
    val timestamp: Long,
    val compositeSha256: String,
    val files: List<BackupFileMeta>
)

data class BackupManifest(
    val schema: Int = 1,
    val seq: Int = 0,
    val lastAutoBackupSec: Long = 0L,
    val slots: List<BackupSlotMeta> = emptyList(),
    val dailySnapshots: List<BackupSlotMeta> = emptyList()
)

enum class BackupStatus {
    CREATED,
    SKIPPED_DISABLED,
    SKIPPED_NO_FILES,
    SKIPPED_DEBOUNCED,
    SKIPPED_DUPLICATE,
    FAILED
}

data class BackupResult(
    val status: BackupStatus,
    val slotId: String? = null,
    val message: String? = null
)

enum class RollbackStatus {
    OK,
    GAME_RUNNING,
    SLOT_NOT_FOUND,
    CORRUPTED,
    FAILED
}

data class RollbackResult(
    val status: RollbackStatus,
    val preRollbackSlotId: String? = null,
    val message: String? = null
)

class SaveBackupManager(
    val backupRoot: File,
    private val isGameRunning: () -> Boolean = { false },
    private val clockSeconds: () -> Long = { System.currentTimeMillis() / 1000L },
    private val debounceSeconds: Long = DEFAULT_DEBOUNCE_SECONDS,
    val usingPrivateFallback: Boolean = false,
    private val disabled: () -> Boolean = { false }
) {
    private val lock = Any()

    companion object {
        const val MAX_ROLLING_SLOTS = 10
        const val MAX_DAILY_SNAPSHOTS = 7
        const val DEFAULT_DEBOUNCE_SECONDS = 60L
        const val PRIVATE_FALLBACK_WARNING =
            "当前备份位于应用私有目录，卸载 APK 将丢失备份；授予全部文件访问权限可启用跨卸载保留。"

        private val DAY_FMT: DateTimeFormatter =
            DateTimeFormatter.ofPattern("yyyyMMdd", Locale.US).withZone(ZoneOffset.UTC)
        private val TS_FMT: DateTimeFormatter =
            DateTimeFormatter.ofPattern("yyyyMMdd_HHmmss", Locale.US).withZone(ZoneOffset.UTC)

        /**
         * Select external persistent backup root when MANAGE_EXTERNAL_STORAGE is granted,
         * otherwise fall back to getExternalFilesDir("backups/saves") with a warning flag.
         */
        fun resolveBackupRoot(
            externalRoot: File,
            privateFallbackRoot: File,
            hasManageExternalStorage: Boolean
        ): Pair<File, Boolean> {
            return if (hasManageExternalStorage) {
                externalRoot to false
            } else {
                privateFallbackRoot to true
            }
        }

        fun sha256Hex(bytes: ByteArray): String {
            val md = MessageDigest.getInstance("SHA-256")
            val digest = md.digest(bytes)
            val sb = StringBuilder(digest.size * 2)
            for (b in digest) {
                val v = b.toInt() and 0xFF
                sb.append("0123456789abcdef"[v ushr 4])
                sb.append("0123456789abcdef"[v and 0x0F])
            }
            return sb.toString()
        }

        private fun isSafeName(name: String): Boolean {
            return name.isNotEmpty() && name != "." && name != ".." &&
                !name.contains('/') && !name.contains('\\')
        }

        internal fun isEligibleSaveFile(name: String): Boolean {
            if (!isSafeName(name)) return false
            val low = name.lowercase(Locale.US)
            if (low == "save.dat" || low == "inputmap1.dat" || low == "inputmap2.dat" ||
                low == "inputmapm.dat" || low == "dw8_achievements.ini"
            ) {
                return true
            }
            if (low.contains(".tmp") || low.contains(".bak")) return false
            return low.endsWith(".dat") || low.endsWith(".sav")
        }

        private fun deleteDirRecursive(file: File) {
            if (file.isDirectory && !Files.isSymbolicLink(file.toPath())) {
                val kids = file.listFiles() ?: emptyArray()
                for (kid in kids) deleteDirRecursive(kid)
            }
            file.delete()
        }

        private fun moveDirAtomic(src: File, dst: File): Boolean {
            return try {
                Files.move(src.toPath(), dst.toPath(), StandardCopyOption.ATOMIC_MOVE)
                true
            } catch (_: AtomicMoveNotSupportedException) {
                src.renameTo(dst)
            } catch (_: Exception) {
                src.renameTo(dst)
            }
        }
    }

    fun warningBannerText(): String? = if (usingPrivateFallback) PRIVATE_FALLBACK_WARNING else null

    fun listManifest(): BackupManifest = synchronized(lock) {
        loadManifestLocked()
    }

    fun triggerBackup(
        saveDir: File,
        bypassDebounce: Boolean = false,
        reason: String = "auto"
    ): BackupResult = synchronized(lock) {
        triggerBackupLocked(saveDir, bypassDebounce, reason)
    }

    fun rollback(saveDir: File, slotId: String): RollbackResult = synchronized(lock) {
        if (!isSafeName(slotId)) {
            return RollbackResult(RollbackStatus.SLOT_NOT_FOUND, message = "Invalid slot id")
        }
        if (isGameRunning()) {
            return RollbackResult(
                RollbackStatus.GAME_RUNNING,
                message = "Cannot rollback while game is running"
            )
        }

        val manifest = loadManifestLocked()
        val slot = manifest.slots.find { it.slotId == slotId }
            ?: manifest.dailySnapshots.find { it.slotId == slotId }
            ?: return RollbackResult(RollbackStatus.SLOT_NOT_FOUND, message = "Slot not found: $slotId")

        if (slot.files.isEmpty()) {
            return RollbackResult(RollbackStatus.CORRUPTED, message = "Slot has no files")
        }

        val slotDir = File(backupRoot, slotId)
        val verified = ArrayList<Pair<String, ByteArray>>(slot.files.size)
        for (meta in slot.files) {
            if (!isSafeName(meta.name)) {
                return RollbackResult(RollbackStatus.CORRUPTED, message = "Unsafe filename in slot")
            }
            val src = File(slotDir, meta.name)
            if (!src.isFile || src.length() != meta.size) {
                return RollbackResult(RollbackStatus.CORRUPTED, message = "Missing or size mismatch: ${meta.name}")
            }
            val bytes = try {
                src.readBytes()
            } catch (e: Exception) {
                return RollbackResult(RollbackStatus.FAILED, message = e.message)
            }
            val actual = sha256Hex(bytes)
            if (!actual.equals(meta.sha256, ignoreCase = true)) {
                return RollbackResult(
                    RollbackStatus.CORRUPTED,
                    message = "SHA-256 mismatch on ${meta.name}"
                )
            }
            verified.add(meta.name to bytes)
        }

        if (!saveDir.exists() && !saveDir.mkdirs() && !saveDir.isDirectory) {
            return RollbackResult(RollbackStatus.FAILED, message = "Cannot create save dir")
        }

        val preRes = triggerBackupLocked(saveDir, bypassDebounce = true, reason = "pre_rollback")
        if (preRes.status == BackupStatus.FAILED) {
            return RollbackResult(RollbackStatus.FAILED, message = "pre_rollback snapshot failed")
        }

        for ((name, bytes) in verified) {
            val dst = File(saveDir, name)
            if (!AtomicFileUtil.writeAtomic(dst, bytes, AtomicPolicy.CRITICAL_DATA)) {
                return RollbackResult(
                    RollbackStatus.FAILED,
                    preRollbackSlotId = preRes.slotId,
                    message = "Failed restoring $name"
                )
            }
        }

        RollbackResult(RollbackStatus.OK, preRollbackSlotId = preRes.slotId)
    }

    private fun triggerBackupLocked(
        saveDir: File,
        bypassDebounce: Boolean,
        reason: String
    ): BackupResult {
        if (disabled()) return BackupResult(BackupStatus.SKIPPED_DISABLED)
        if (!saveDir.isDirectory) return BackupResult(BackupStatus.SKIPPED_NO_FILES)

        if (!backupRoot.exists() && !backupRoot.mkdirs() && !backupRoot.isDirectory) {
            return BackupResult(BackupStatus.FAILED, message = "Cannot create backup root")
        }

        val isPreRollback = (reason == "pre_rollback")
        val forceBypass = bypassDebounce || isPreRollback
        val manifest = loadManifestLocked()
        val nowSec = clockSeconds()

        if (!forceBypass && manifest.lastAutoBackupSec > 0L && debounceSeconds > 0L) {
            val elapsed = nowSec - manifest.lastAutoBackupSec
            if (elapsed in 0L until debounceSeconds) {
                return BackupResult(BackupStatus.SKIPPED_DEBOUNCED)
            }
        }

        val eligible = (saveDir.listFiles() ?: emptyArray())
            .filter { it.isFile && it.length() > 0L && isEligibleSaveFile(it.name) }
            .sortedBy { it.name }

        if (eligible.isEmpty()) {
            return BackupResult(BackupStatus.SKIPPED_NO_FILES)
        }

        val compositeDigest = MessageDigest.getInstance("SHA-256")
        val staged = ArrayList<Triple<String, ByteArray, String>>(eligible.size)
        for (f in eligible) {
            val bytes = try {
                f.readBytes()
            } catch (e: Exception) {
                return BackupResult(BackupStatus.FAILED, message = e.message)
            }
            if (bytes.isEmpty()) continue
            val fileHash = sha256Hex(bytes)
            staged.add(Triple(f.name, bytes, fileHash))
            compositeDigest.update(f.name.toByteArray(Charsets.UTF_8))
            compositeDigest.update(0)
            compositeDigest.update(bytes.size.toString().toByteArray(Charsets.UTF_8))
            compositeDigest.update(0)
            compositeDigest.update(bytes)
        }

        if (staged.isEmpty()) {
            return BackupResult(BackupStatus.SKIPPED_NO_FILES)
        }

        val compositeHex = digestToHex(compositeDigest.digest())
        if (!isPreRollback && manifest.slots.isNotEmpty() &&
            manifest.slots.last().compositeSha256 == compositeHex
        ) {
            return BackupResult(BackupStatus.SKIPPED_DUPLICATE)
        }

        val nextSeq = manifest.seq + 1
        val instant = Instant.ofEpochSecond(nowSec)
        val day = DAY_FMT.format(instant)
        val ts = TS_FMT.format(instant)
        val seqStr = String.format(Locale.US, "%03d", nextSeq % 1000)
        val slotId = if (isPreRollback) "${ts}_${seqStr}_pre_rollback" else "${ts}_${seqStr}"

        val stagingDir = File(backupRoot, ".staging_$slotId")
        val finalDir = File(backupRoot, slotId)
        if (stagingDir.exists()) deleteDirRecursive(stagingDir)
        if (!stagingDir.mkdirs()) {
            return BackupResult(BackupStatus.FAILED, message = "Cannot create staging dir")
        }

        val fileMetas = ArrayList<BackupFileMeta>(staged.size)
        val shaLines = StringBuilder()
        for ((name, bytes, hash) in staged) {
            val dst = File(stagingDir, name)
            if (!AtomicFileUtil.writeAtomic(dst, bytes, AtomicPolicy.REGENERABLE_CACHE, keepBak = false)) {
                deleteDirRecursive(stagingDir)
                return BackupResult(BackupStatus.FAILED, message = "Failed writing $name")
            }
            fileMetas.add(BackupFileMeta(name, bytes.size.toLong(), hash))
            shaLines.append(hash).append("  ").append(name).append('\n')
        }
        shaLines.append("# composite=").append(compositeHex).append('\n')

        val shaFile = File(stagingDir, "slot.sha256")
        if (!AtomicFileUtil.writeAtomicText(shaFile, shaLines.toString(), AtomicPolicy.CRITICAL_DATA)) {
            deleteDirRecursive(stagingDir)
            return BackupResult(BackupStatus.FAILED, message = "Failed writing slot.sha256")
        }

        if (!moveDirAtomic(stagingDir, finalDir)) {
            deleteDirRecursive(stagingDir)
            return BackupResult(BackupStatus.FAILED, message = "Failed renaming staging dir")
        }
        AtomicFileUtil.syncParentDir(finalDir)

        val newSlot = BackupSlotMeta(
            slotId = slotId,
            day = day,
            reason = reason,
            timestamp = nowSec,
            compositeSha256 = compositeHex,
            files = fileMetas
        )

        val evictedIds = ArrayList<String>()
        val newSlots = manifest.slots.toMutableList()
        newSlots.add(newSlot)
        while (newSlots.size > MAX_ROLLING_SLOTS) {
            evictedIds.add(newSlots.removeAt(0).slotId)
        }

        val newDaily = manifest.dailySnapshots.toMutableList()
        val newLastAuto = if (!isPreRollback) {
            val existingIdx = newDaily.indexOfFirst { it.day == day }
            if (existingIdx >= 0) {
                val oldId = newDaily[existingIdx].slotId
                if (oldId != slotId) evictedIds.add(oldId)
                newDaily[existingIdx] = newSlot
            } else {
                newDaily.add(newSlot)
                while (newDaily.size > MAX_DAILY_SNAPSHOTS) {
                    evictedIds.add(newDaily.removeAt(0).slotId)
                }
            }
            nowSec
        } else {
            manifest.lastAutoBackupSec
        }

        val updated = BackupManifest(
            schema = 1,
            seq = nextSeq,
            lastAutoBackupSec = newLastAuto,
            slots = newSlots,
            dailySnapshots = newDaily
        )

        if (!saveManifestLocked(updated)) {
            return BackupResult(BackupStatus.FAILED, message = "Failed saving manifest.json")
        }

        val retained = HashSet<String>()
        for (s in updated.slots) retained.add(s.slotId)
        for (s in updated.dailySnapshots) retained.add(s.slotId)
        for (id in evictedIds) {
            if (!retained.contains(id)) {
                deleteDirRecursive(File(backupRoot, id))
            }
        }

        return BackupResult(BackupStatus.CREATED, slotId = slotId)
    }

    private fun digestToHex(digest: ByteArray): String {
        val sb = StringBuilder(digest.size * 2)
        for (b in digest) {
            val v = b.toInt() and 0xFF
            sb.append("0123456789abcdef"[v ushr 4])
            sb.append("0123456789abcdef"[v and 0x0F])
        }
        return sb.toString()
    }

    private fun manifestFile(): File = File(backupRoot, "manifest.json")

    private fun loadManifestLocked(): BackupManifest {
        val text = AtomicFileUtil.readTextWithBakFallback(manifestFile()) { s ->
            try {
                parseManifestJson(s)
                true
            } catch (_: Exception) {
                false
            }
        } ?: return BackupManifest()
        return try {
            parseManifestJson(text)
        } catch (_: Exception) {
            BackupManifest()
        }
    }

    private fun saveManifestLocked(m: BackupManifest): Boolean {
        val json = serializeManifestJson(m)
        return AtomicFileUtil.writeAtomicText(manifestFile(), json, AtomicPolicy.CRITICAL_DATA)
    }

    // --- Minimal dependency-free JSON codec for manifest.json ---

    private fun escapeJson(s: String): String {
        val sb = StringBuilder(s.length + 2)
        sb.append('"')
        for (ch in s) {
            when (ch) {
                '"' -> sb.append("\\\"")
                '\\' -> sb.append("\\\\")
                '\n' -> sb.append("\\n")
                '\r' -> sb.append("\\r")
                '\t' -> sb.append("\\t")
                else -> if (ch.code >= 0x20) sb.append(ch)
            }
        }
        sb.append('"')
        return sb.toString()
    }

    private fun serializeSlot(s: BackupSlotMeta): String {
        val sb = StringBuilder()
        sb.append("{\"slot_id\":").append(escapeJson(s.slotId))
        sb.append(",\"day\":").append(escapeJson(s.day))
        sb.append(",\"reason\":").append(escapeJson(s.reason))
        sb.append(",\"timestamp\":").append(s.timestamp)
        sb.append(",\"composite_sha256\":").append(escapeJson(s.compositeSha256))
        sb.append(",\"files\":[")
        s.files.forEachIndexed { idx, f ->
            if (idx > 0) sb.append(',')
            sb.append("{\"name\":").append(escapeJson(f.name))
            sb.append(",\"size\":").append(f.size)
            sb.append(",\"sha256\":").append(escapeJson(f.sha256))
            sb.append('}')
        }
        sb.append("]}")
        return sb.toString()
    }

    private fun serializeManifestJson(m: BackupManifest): String {
        val sb = StringBuilder()
        sb.append("{\"schema\":1,\"seq\":").append(m.seq)
        sb.append(",\"last_auto_backup_s\":").append(m.lastAutoBackupSec)
        sb.append(",\"slots\":[")
        m.slots.forEachIndexed { idx, s ->
            if (idx > 0) sb.append(',')
            sb.append(serializeSlot(s))
        }
        sb.append("],\"daily_snapshots\":[")
        m.dailySnapshots.forEachIndexed { idx, s ->
            if (idx > 0) sb.append(',')
            sb.append(serializeSlot(s))
        }
        sb.append("]}\n")
        return sb.toString()
    }

    private class JsonReader(private val s: String) {
        var pos = 0

        fun skipWs() {
            while (pos < s.length && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
                pos++
            }
        }

        fun expect(ch: Char) {
            skipWs()
            if (pos >= s.length || s[pos] != ch) {
                throw IllegalArgumentException("Expected '$ch' at $pos")
            }
            pos++
        }

        fun peek(): Char {
            skipWs()
            return if (pos < s.length) s[pos] else '\u0000'
        }

        fun readString(): String {
            expect('"')
            val sb = StringBuilder()
            while (pos < s.length && s[pos] != '"') {
                val c = s[pos++]
                if (c == '\\') {
                    if (pos >= s.length) throw IllegalArgumentException("Unterminated escape")
                    when (val e = s[pos++]) {
                        '"', '\\', '/' -> sb.append(e)
                        'n' -> sb.append('\n')
                        'r' -> sb.append('\r')
                        't' -> sb.append('\t')
                        else -> sb.append(e)
                    }
                } else {
                    sb.append(c)
                }
            }
            expect('"')
            return sb.toString()
        }

        fun readLong(): Long {
            skipWs()
            val start = pos
            if (pos < s.length && s[pos] == '-') pos++
            while (pos < s.length && s[pos].isDigit()) pos++
            if (pos == start) throw IllegalArgumentException("Expected integer at $pos")
            return s.substring(start, pos).toLong()
        }

        fun skipValue() {
            when (peek()) {
                '"' -> readString()
                '{' -> {
                    expect('{')
                    if (peek() == '}') {
                        pos++
                        return
                    }
                    while (true) {
                        readString()
                        expect(':')
                        skipValue()
                        if (peek() == ',') pos++ else break
                    }
                    expect('}')
                }
                '[' -> {
                    expect('[')
                    if (peek() == ']') {
                        pos++
                        return
                    }
                    while (true) {
                        skipValue()
                        if (peek() == ',') pos++ else break
                    }
                    expect(']')
                }
                else -> {
                    val start = pos
                    while (pos < s.length && s[pos] != ',' && s[pos] != '}' && s[pos] != ']' && !s[pos].isWhitespace()) {
                        pos++
                    }
                    if (pos == start) throw IllegalArgumentException("Unexpected token at $pos")
                }
            }
        }
    }

    private fun parseFileMeta(r: JsonReader): BackupFileMeta {
        var name = ""
        var size = 0L
        var sha = ""
        r.expect('{')
        while (r.peek() != '}') {
            val key = r.readString()
            r.expect(':')
            when (key) {
                "name" -> name = r.readString()
                "size" -> size = r.readLong()
                "sha256" -> sha = r.readString()
                else -> r.skipValue()
            }
            if (r.peek() == ',') r.pos++
        }
        r.expect('}')
        return BackupFileMeta(name, size, sha)
    }

    private fun parseSlotMeta(r: JsonReader): BackupSlotMeta {
        var slotId = ""
        var day = ""
        var reason = "auto"
        var ts = 0L
        var composite = ""
        val files = ArrayList<BackupFileMeta>()
        r.expect('{')
        while (r.peek() != '}') {
            val key = r.readString()
            r.expect(':')
            when (key) {
                "slot_id" -> slotId = r.readString()
                "day" -> day = r.readString()
                "reason" -> reason = r.readString()
                "timestamp" -> ts = r.readLong()
                "composite_sha256" -> composite = r.readString()
                "files" -> {
                    r.expect('[')
                    while (r.peek() != ']') {
                        files.add(parseFileMeta(r))
                        if (r.peek() == ',') r.pos++
                    }
                    r.expect(']')
                }
                else -> r.skipValue()
            }
            if (r.peek() == ',') r.pos++
        }
        r.expect('}')
        return BackupSlotMeta(slotId, day, reason, ts, composite, files)
    }

    private fun parseManifestJson(json: String): BackupManifest {
        val r = JsonReader(json)
        var schema = 1
        var seq = 0
        var lastAuto = 0L
        val slots = ArrayList<BackupSlotMeta>()
        val daily = ArrayList<BackupSlotMeta>()
        r.expect('{')
        while (r.peek() != '}') {
            val key = r.readString()
            r.expect(':')
            when (key) {
                "schema" -> schema = r.readLong().toInt()
                "seq" -> seq = r.readLong().toInt()
                "last_auto_backup_s" -> lastAuto = r.readLong()
                "slots" -> {
                    r.expect('[')
                    while (r.peek() != ']') {
                        slots.add(parseSlotMeta(r))
                        if (r.peek() == ',') r.pos++
                    }
                    r.expect(']')
                }
                "daily_snapshots" -> {
                    r.expect('[')
                    while (r.peek() != ']') {
                        daily.add(parseSlotMeta(r))
                        if (r.peek() == ',') r.pos++
                    }
                    r.expect(']')
                }
                else -> r.skipValue()
            }
            if (r.peek() == ',') r.pos++
        }
        r.expect('}')
        return BackupManifest(schema, seq, lastAuto, slots, daily)
    }
}
