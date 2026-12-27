package com.dw8recomp

import java.io.File
import java.io.IOException
import java.nio.file.Files

/**
 * Offline pure-JVM test runner for AtomicFileUtil and SaveBackupManager.
 * No external JUnit dependency so run_kotlin_jvm_tests.sh executes it directly.
 */
private fun checkTrue(cond: Boolean, msg: String) {
    if (!cond) throw AssertionError("FAIL: $msg")
}

private fun deleteTree(f: File) {
    if (f.isDirectory && !Files.isSymbolicLink(f.toPath())) {
        (f.listFiles() ?: emptyArray()).forEach { deleteTree(it) }
    }
    f.delete()
}

private fun testAtomicFileUtil() {
    val dir = Files.createTempDirectory("dw8_kt_atomic_").toFile()
    try {
        val target = File(dir, "touch_config_v1.json")
        val bak = File(dir, "touch_config_v1.json.bak")
        checkTrue(AtomicFileUtil.writeAtomicText(target, "{\"v\":1}", AtomicPolicy.CRITICAL_DATA), "write v1")
        checkTrue(AtomicFileUtil.writeAtomicText(target, "{\"v\":2}", AtomicPolicy.CRITICAL_DATA), "write v2")
        checkTrue(bak.isFile, "CRITICAL_DATA must create .bak")
        checkTrue(target.readText() == "{\"v\":2}", "target should be v2")
        checkTrue(bak.readText() == "{\"v\":1}", "bak should be v1")

        // Corrupt primary -> recover from .bak without clobbering .bak
        target.writeText("{CORRUPT")
        val recovered = AtomicFileUtil.readTextWithBakFallback(target) { it.startsWith("{\"v\":") }
        checkTrue(recovered == "{\"v\":1}", "recovered should be v1, got $recovered")
        checkTrue(target.readText() == "{\"v\":1}", "target restored to v1")
        checkTrue(bak.readText() == "{\"v\":1}", "bak preserved after recovery")

        // REGENERABLE_CACHE must NOT create .bak
        val cache = File(dir, "prewarm.stamp")
        val cacheBak = File(dir, "prewarm.stamp.bak")
        checkTrue(AtomicFileUtil.writeAtomicText(cache, "stamp1", AtomicPolicy.REGENERABLE_CACHE), "cache v1")
        checkTrue(AtomicFileUtil.writeAtomicText(cache, "stamp2", AtomicPolicy.REGENERABLE_CACHE), "cache v2")
        checkTrue(!cacheBak.exists(), "REGENERABLE_CACHE must NOT create .bak")
        checkTrue(cache.readText() == "stamp2", "cache content v2")

        // FUSE sync error tolerance (EINVAL/EROFS/EACCES/EBADF tolerated; EIO fails)
        val fuseTarget = File(dir, "fuse.dat")
        for (err in listOf("EINVAL", "EROFS", "EACCES", "EBADF")) {
            val ok = AtomicFileUtil.writeAtomicText(
                fuseTarget,
                "ok_$err",
                AtomicPolicy.CRITICAL_DATA,
                fsyncDirOverride = { throw IOException(err) }
            )
            checkTrue(ok, "FUSE error $err should be tolerated")
            checkTrue(fuseTarget.readText() == "ok_$err", "fuse target content mismatch")
        }
        val eioOk = AtomicFileUtil.writeAtomicText(
            fuseTarget,
            "should_fail",
            AtomicPolicy.CRITICAL_DATA,
            fsyncDirOverride = { throw IOException("EIO: Input/output error") }
        )
        checkTrue(!eioOk, "EIO must fail")

        // Orphan cleanup removes .tmp & .staging_* and preserves .bak
        val t1 = File(dir, "save.dat.123.456.7.tmp").apply { writeText("x") }
        val t2 = File(dir, "save.dat.tmp").apply { writeText("y") }
        val stage = File(dir, ".staging_20261227").apply { mkdirs() }
        File(stage, "partial.dat").writeText("z")
        val removed = AtomicFileUtil.cleanupDir(dir)
        checkTrue(removed == 3, "expected 3 orphan items removed, got $removed")
        checkTrue(!t1.exists() && !t2.exists() && !stage.exists(), "orphans must be removed")
        checkTrue(bak.isFile, "valid .bak must be preserved")

        println("[PASS] Kotlin AtomicFileUtil tests")
    } finally {
        deleteTree(dir)
    }
}

private fun testSaveBackupManager() {
    val root = Files.createTempDirectory("dw8_kt_backup_").toFile()
    val saveDir = Files.createTempDirectory("dw8_kt_save_").toFile()
    try {
        var nowSec = 1798372800L // 2026-12-27T12:00:00Z
        var running = false
        val mgr = SaveBackupManager(
            backupRoot = root,
            isGameRunning = { running },
            clockSeconds = { nowSec },
            debounceSeconds = 60L,
            usingPrivateFallback = true
        )
        checkTrue(mgr.warningBannerText() != null, "private fallback warning banner must be set")

        // Resolve helper check
        val (extChosen, extFallback) = SaveBackupManager.resolveBackupRoot(
            File("/sdcard/DW8_Backups/saves"),
            File("/data/ext/backups/saves"),
            hasManageExternalStorage = true
        )
        checkTrue(!extFallback && extChosen.path.contains("DW8_Backups"), "granted uses external root")
        val (privChosen, privFallback) = SaveBackupManager.resolveBackupRoot(
            File("/sdcard/DW8_Backups/saves"),
            File("/data/ext/backups/saves"),
            hasManageExternalStorage = false
        )
        checkTrue(privFallback && privChosen.path.contains("backups/saves"), "denied uses private fallback")

        val saveFile = File(saveDir, "save.dat")

        // 1. Create 15 distinct backups -> capped at 10 FIFO rolling slots
        for (i in 0 until 15) {
            saveFile.writeText("SAVE_KT_V$i")
            nowSec += 120L
            val r = mgr.triggerBackup(saveDir, bypassDebounce = false, reason = "auto")
            checkTrue(r.status == BackupStatus.CREATED, "backup $i should be created, got ${r.status}")
        }
        val m1 = mgr.listManifest()
        checkTrue(m1.slots.size == 10, "expected 10 rolling slots, got ${m1.slots.size}")

        // 2. Zero-I/O deduplication
        nowSec += 120L
        val dupRes = mgr.triggerBackup(saveDir, bypassDebounce = true, reason = "manual")
        checkTrue(dupRes.status == BackupStatus.SKIPPED_DUPLICATE, "identical save must dedup")

        // 3. 60 s debounce + bypass
        for (k in 0 until 4) {
            saveFile.writeText("DEBOUNCE_$k")
            nowSec += 10L
            val dr = mgr.triggerBackup(saveDir, bypassDebounce = false, reason = "auto")
            if (k == 0) checkTrue(dr.status == BackupStatus.CREATED, "first debounce write creates")
            else checkTrue(dr.status == BackupStatus.SKIPPED_DEBOUNCED, "subsequent <60s debounced")
        }
        val bypassRes = mgr.triggerBackup(saveDir, bypassDebounce = true, reason = "onPause")
        checkTrue(bypassRes.status == BackupStatus.CREATED, "bypass must write immediately")

        // 4. Tamper rejection, game-running lock, valid rollback + pre_rollback
        val targetSlot = mgr.listManifest().slots.first().slotId
        val slotSave = File(File(root, targetSlot), "save.dat")
        val origBytes = slotSave.readBytes()
        val tampered = origBytes.copyOf()
        tampered[0] = (tampered[0].toInt() xor 0x01).toByte()
        slotSave.writeBytes(tampered)
        checkTrue(mgr.rollback(saveDir, targetSlot).status == RollbackStatus.CORRUPTED, "tamper rejected")
        slotSave.writeBytes(origBytes)

        running = true
        checkTrue(mgr.rollback(saveDir, targetSlot).status == RollbackStatus.GAME_RUNNING, "running lock")
        running = false

        nowSec += 120L
        val rbRes = mgr.rollback(saveDir, targetSlot)
        checkTrue(rbRes.status == RollbackStatus.OK, "valid rollback ok")
        checkTrue(rbRes.preRollbackSlotId != null, "pre_rollback snapshot created")
        checkTrue(
            SaveBackupManager.sha256Hex(saveFile.readBytes()) == SaveBackupManager.sha256Hex(origBytes),
            "restored SHA-256 matches"
        )

        // 5. 12 calendar days -> daily_snapshots == 7 and total dirs <= 17
        val dailyRoot = Files.createTempDirectory("dw8_kt_daily_").toFile()
        try {
            var dClock = 1798372800L
            val dailyMgr = SaveBackupManager(dailyRoot, clockSeconds = { dClock })
            for (d in 0 until 12) {
                saveFile.writeText("DAY_KT_$d")
                val r = dailyMgr.triggerBackup(saveDir, bypassDebounce = false, reason = "auto")
                checkTrue(r.status == BackupStatus.CREATED, "day $d created")
                dClock += 86400L
            }
            val dm = dailyMgr.listManifest()
            checkTrue(dm.dailySnapshots.size == 7, "expected 7 daily snapshots, got ${dm.dailySnapshots.size}")
            checkTrue(dm.slots.size == 10, "expected 10 rolling slots, got ${dm.slots.size}")
            val retainedDirs = (dailyRoot.listFiles() ?: emptyArray()).count { it.isDirectory }
            checkTrue(retainedDirs <= 17, "expected <= 17 retained dirs, got $retainedDirs")
        } finally {
            deleteTree(dailyRoot)
        }

        println("[PASS] Kotlin SaveBackupManager tests")
    } finally {
        deleteTree(root)
        deleteTree(saveDir)
    }
}

fun main() {
    println("=== DW8 WP-A4 Kotlin Storage JVM Tests ===")
    testAtomicFileUtil()
    testSaveBackupManager()
    println("=== ALL KOTLIN STORAGE JVM TESTS PASSED ===")
}
