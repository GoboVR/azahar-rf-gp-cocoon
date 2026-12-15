// Licensed under GPLv2 or any later version
package org.citra.citra_emu.features.updatechecker

import java.io.File

private const val root = "https://github.com/GoboVR/azahar-rf-gp-cocoon/releases/download"
private val digest = "a1".repeat(32)

private fun asset(version: String, solo: Boolean): String {
    val name = "Azahar-RF-GP-$version" + (if (solo) "-Solo" else "") + "-arm64.apk"
    return """{"name":"$name","state":"uploaded","size":1024,"digest":"sha256:$digest",
        "browser_download_url":"$root/gp-v$version/$name"}"""
}

private fun release(v: String, pre: Boolean = false, files: String = asset(v,true) + "," + asset(v,false)) =
    """{"tag_name":"gp-v$v","draft":false,"prerelease":$pre,"body":" GP notes ","assets":[$files]}"""

fun main(args: Array<String>) {
    check(GpReleases.API == "https://api.github.com/repos/GoboVR/azahar-rf-gp-cocoon/releases?per_page=30")
    val normal = release("1.0.4")
    val beta = release("1.0.4a", true)
    for (solo in listOf(false, true)) {
        fun pick(items: String, installed: String = "1.0.3", pre: Boolean = false) =
            GpReleases.latest("[$items]", installed, solo, pre)
        val chosen = checkNotNull(pick("$beta,$normal"))
        check(chosen.name == "1.0.4" && !chosen.candidate && chosen.notes == "GP notes")
        check(chosen.apkUrl.endsWith(if (solo) "-Solo-arm64.apk" else "-1.0.4-arm64.apk"))
        check(chosen.apkSha256 == digest && chosen.apkSize == 1024L)
        check(pick("$normal,$beta", pre = true)?.name == "1.0.4a")
        check(pick(beta, "1.0.4", true)?.candidate == true)
        check(pick(beta, "1.0.4", false) == null)
        check(pick(release("1.0.5"), "1.0.4a")?.name == "1.0.5")
        check(pick(release("1.0.10") + "," + release("1.0.9"))?.name == "1.0.10")
        check(pick("$normal,$beta", "1.0.4a", true) == null)
        check(pick(normal, "1.0.4") == null)
        val beta2 = release("1.1.0-beta2", true)
        val beta10 = release("1.1.0-beta10", true)
        val stable = release("1.1.0")
        check(pick(beta2, "1.1.0-beta1", false) == null)
        check(pick(beta2, "1.1.0-beta1", true)?.name == "1.1.0-beta2")
        check(pick(beta2, "1.1.0-beta2", true) == null)
        check(pick("$beta10,$beta2", "1.1.0-beta1", true)?.name == "1.1.0-beta10")
        check(pick("$stable,$beta10", "1.1.0-beta2", true)?.name == "1.1.0")
        check(pick(stable, "1.1.0-beta2", false)?.name == "1.1.0")
        check(pick(beta10, "1.1.0", true) == null)
        check(pick(release("1.1.0-beta3"), "1.1.0-beta2") == null)
        check(pick(release("1.0.2a", true), "1.0.2", true)?.name == "1.0.2a")
        for (invalid in listOf("0", "01", "-1", "1b", "", "2147483648")) {
            check(pick(release("1.1.0-beta$invalid", true), pre = true) == null)
        }
        val f = asset("1.0.5", solo)
        for (bad in listOf(
            release("1.0.5", files = asset("1.0.5", !solo)),
            release("1.0.5", files = "$f,$f"),
            release("1.0.5", files = asset("1.0.6", solo)),
            release("1.0.5", files = ""),
            release("999999999999999.0.5"), release("1.0.5x1"),
            normal.replace("gp-v", "rf-v"),
            normal.replace("\"draft\":false", "\"draft\":true"),
            normal.replace("prerelease", "missing"),
            normal.replace("uploaded", "new"),
            normal.replace(digest, "invalid"),
            normal.replace("digest", "missing"),
            normal.replace("1024", "0"),
            normal.replace(root, "https://github.com/rfandango/azahar-rf/releases/download"),
            "null", """{"assets":null}"""
        )) {
            val result = runCatching { pick(bad, pre = true) }
            check(result.getOrNull() == null &&
                (result.isSuccess || result.exceptionOrNull() is GpReleases.InvalidRelease)) { bad }
            check(pick("$bad,$normal") == chosen)
        }
        check(runCatching { GpReleases.latest("{", "1.0.3", solo, false) }.isFailure)
        if (args.isNotEmpty()) {
            // Optional snapshot of the public list up to and including gp-v1.0.2a.
            val json = File(args[0]).readText().removePrefix("\uFEFF")
            check(GpReleases.latest(json, "1.0.3", solo, true) == null)
            val result = checkNotNull(GpReleases.latest(json, "1.0.2", solo, true))
            check(result.name == "1.0.2a" && result.apkUrl.contains("-Solo-") == solo)
            if (solo) {
                check(runCatching { GpReleases.latest(json, "1.0.1", true, false) }
                    .exceptionOrNull() is GpReleases.InvalidRelease)
            } else {
                check(GpReleases.latest(json, "1.0.1", false, false)?.name == "1.0.2")
            }
        }
    }
    println("GP version ordering, channels, package selection and metadata checks passed")
}
