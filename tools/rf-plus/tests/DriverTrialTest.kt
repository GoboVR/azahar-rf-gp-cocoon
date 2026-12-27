// Licensed under GPLv3 or any later version
package org.citra.citra_emu.utils

import java.io.File
import kotlin.io.path.createTempDirectory

/** Run as a plain JVM program with DriverTrial.kt. No Android or Vulkan device required. */
fun main() {
    val dir = createTempDirectory("gp-driver-").toFile()
    try {
        checkDriverSelection(dir)
        checkDriverChanges()
        checkDriverSwitchGate()
        checkUpgrade(dir)
        val record = File(dir, "custom")
        val system = { DriverTrial.SYSTEM }
        val never: (Boolean) -> Int = { error("Blocked driver attempted") }
        val key = "1 vendor build"
        fun attempt(retry: Boolean = false, candidate: (Boolean) -> Int) =
            DriverTrial.load(record, key, retry, system, candidate = candidate)

        check(attempt {
            check(it && record.readText() == "running $key")
            DriverTrial.REQUESTED
        } == DriverTrial.Result(DriverTrial.REQUESTED))
        check(attempt {
            check(!it)
            DriverTrial.SYSTEM
        } == DriverTrial.Result(DriverTrial.SYSTEM, DriverTrial.Issue.FAILED))
        check(attempt(candidate = never).issue == DriverTrial.Issue.FAILED)
        val interrupted = runCatching {
            attempt(retry = true) {
                check(it)
                error("Interrupt")
            }
        }
        check(interrupted.exceptionOrNull()?.message == "Interrupt")
        check(attempt(candidate = never) ==
            DriverTrial.Result(DriverTrial.SYSTEM, DriverTrial.Issue.INTERRUPTED))
        check(DriverTrial.load(File(dir, "builtin"), key, false, system) {
            check(it)
            DriverTrial.REQUESTED
        }.issue == DriverTrial.Issue.NONE)
        check(attempt(candidate = never).issue == DriverTrial.Issue.INTERRUPTED)
        check(attempt(retry = true) {
            check(it)
            DriverTrial.REQUESTED
        }.loader == DriverTrial.REQUESTED)
        check(attempt {
            check(!it)
            DriverTrial.REQUESTED
        }.issue == DriverTrial.Issue.NONE)
        check(DriverTrial.load(record, "new", false, system) {
            check(it)
            DriverTrial.UNAVAILABLE
        } == DriverTrial.Result(DriverTrial.UNAVAILABLE, DriverTrial.Issue.FAILED))
        check(DriverTrial.load(record, "new", false, { DriverTrial.UNAVAILABLE }, candidate = never)
            .loader == DriverTrial.UNAVAILABLE)
        check(DriverTrial.load(File(dir, "missing/trial"), key, false, system, candidate = never) ==
            DriverTrial.Result(DriverTrial.SYSTEM, DriverTrial.Issue.STORAGE))
        println("PASS driver trial, cache, recovery, isolation, retry, invalidation and storage")
    } finally {
        dir.deleteRecursively()
    }
}

private fun checkUpgrade(dir: File) {
    val trial = File(dir, "upgrade")
    val key = "34588643 test"
    fun boot(candidate: (Boolean) -> Int) =
        DriverTrial.load(trial, key, false, { DriverTrial.SYSTEM }, coldStart = true,
            candidate = candidate)
    val never: (Boolean) -> Int = { error("Blocked driver attempted") }
    trial.writeText("fails 34581835 test")
    check(boot { check(it); DriverTrial.SYSTEM }.issue == DriverTrial.Issue.FAILED)
    check(trial.readText() == "fails $key")
    check(boot {
        check(it && trial.readText() == "running $key")
        DriverTrial.REQUESTED
    }.loader == DriverTrial.REQUESTED)
    repeat(5) { check(boot { check(!it); DriverTrial.REQUESTED }.loader == DriverTrial.REQUESTED) }
    // A clean failure of the cached loader also gets exactly one new probe.
    check(boot { check(!it); DriverTrial.SYSTEM }.issue == DriverTrial.Issue.FAILED)
    check(boot { check(it); DriverTrial.UNAVAILABLE }.issue == DriverTrial.Issue.FAILED)
    repeat(5) { check(boot(never).issue == DriverTrial.Issue.FAILED) }
    trial.writeText("fails $key")
    check(runCatching { boot { error("exit") } }.isFailure)
    repeat(5) { check(boot(never).issue == DriverTrial.Issue.INTERRUPTED) }
    check(DriverTrial.load(trial, key, true, { DriverTrial.SYSTEM }) {
        check(it)
        DriverTrial.SYSTEM
    }.issue == DriverTrial.Issue.FAILED)
    check(boot(never).issue == DriverTrial.Issue.FAILED)
    trial.writeText("fails $key")
    check(boot {
        check(File(dir, "upgrade.new").mkdir())
        DriverTrial.SYSTEM
    }.issue == DriverTrial.Issue.STORAGE)
    check(boot(never).issue == DriverTrial.Issue.INTERRUPTED)
    println("PASS upgrade recovery, cached loader failure, retry limit, crash and failed publish")
}

private fun checkDriverSelection(dir: File) {
    val target = File(dir, "gpu_driver")
    val backup = File(dir, "gpu_driver_previous")
    val staged = File(dir, "gpu_driver_staged")
    val selection = DriverSelection(target) { error(it) }
    val meta = File(target, "meta.json")
    check(selection.recover())
    check(target.mkdir())
    meta.writeText("A")

    // Exit before commit. Only the backup is authoritative.
    check(target.renameTo(backup))
    check(staged.mkdir())
    File(staged, "meta.json").writeText("partial")
    check(selection.recover() && meta.readText() == "A")
    check(!selection.replace { false })
    check(!staged.exists() && meta.readText() == "A")
    check(runCatching {
        selection.replace { throw java.io.IOException("extraction interrupted") }
    }.exceptionOrNull() is java.io.IOException)
    check(!staged.exists() && meta.readText() == "A")
    // Force the final rename to fail after the old selection has moved aside.
    check(!selection.replace { it.delete() })
    check(meta.readText() == "A" && !backup.exists())

    // Exit after commit. B wins over A, then the empty default must survive a restart.
    check(target.renameTo(backup) && target.mkdir())
    meta.writeText("B")
    check(selection.recover() && meta.readText() == "B")
    check(!backup.exists())
    check(backup.mkdir())
    File(backup, "meta.json").writeText("A")
    check(selection.replace { true })
    check(selection.recover() && target.isDirectory && target.listFiles()!!.isEmpty())
    check(!backup.exists() && !staged.exists())
    check(selection.replace { File(it, "use_system_driver").createNewFile() })
    check(selection.recover() && File(target, "use_system_driver").isFile)
    // Cleanup failure after publishing C must leave C active and block unsafe replacement.
    var warned = false
    val blocked = DriverSelection(target, removeBackup = { false }) { warned = true }
    check(blocked.replace {
        File(it, "meta.json").writeText("C")
        true
    })
    check(warned && backup.isDirectory && meta.readText() == "C")
    check(blocked.recover() && !blocked.replace { true })
    check(meta.readText() == "C")
    check(selection.recover() && !backup.exists() && meta.readText() == "C")
    check(!File(target, "use_system_driver").exists())
    println("PASS driver switching, rollback, stale backup, default and system selection")
}

private fun checkDriverChanges() {
    val packages = listOf("A", "B", "C", "D")
    val never: (String) -> Boolean = { error("Deleted before activation") }
    check(DriverChanges.apply(packages, { false }, never) == DriverChanges.Result(false, packages))
    check(DriverChanges.apply(packages, { throw java.io.IOException() }, never).retained == packages)
    var active = "A"
    val attempted = mutableListOf<String>()
    val result = DriverChanges.apply(packages, activate = {
        active = "system"
        true
    }) {
        check(active == "system")
        attempted.add(it)
        when (it) {
            "A" -> false
            "B" -> throw SecurityException()
            "C" -> throw java.io.IOException()
            else -> true
        }
    }
    check(result.applied && result.retained == packages.take(3) && attempted == packages)
    check(DriverChanges.apply(result.retained, { true }) { true }.retained.isEmpty())
    println("PASS driver activation before deletion, partial failure and retry")
}

private fun checkDriverSwitchGate() {
    val started = java.util.concurrent.CountDownLatch(1)
    val result = java.util.concurrent.CompletableFuture<String>()
    var driver = "A"
    val first = DriverSwitchGate.begin()
    val second = DriverSwitchGate.begin()
    val worker = kotlin.concurrent.thread {
        started.countDown()
        DriverSwitchGate.awaitReady()
        result.complete(driver)
    }
    check(started.await(5, java.util.concurrent.TimeUnit.SECONDS))
    first.close()
    first.close()
    check(!result.isDone)
    driver = "B"
    second.close()
    check(result.get(5, java.util.concurrent.TimeUnit.SECONDS) == "B")
    worker.join()
    val zip = ByteArray(32000) { it.toByte() }
    check(driverDigest(zip.inputStream()).contentEquals(driverDigest(zip.inputStream())))
    check(!driverDigest(zip.inputStream()).contentEquals(driverDigest(zip.inputStream(0, 200))))

}
