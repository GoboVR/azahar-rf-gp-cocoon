// Licensed under GPLv2 or any later version
package org.citra.citra_emu.features.updatechecker

import java.io.IOException
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.longOrNull

data class GpRelease(
    val name: String,
    val notes: String,
    val candidate: Boolean,
    val apkUrl: String,
    val apkSize: Long,
    val apkSha256: String
)

/** Only GP tags and the APK for this installation are eligible, regardless of upload order. */
internal object GpReleases {
    private const val REPOSITORY = "GoboVR/azahar-rf-gp-cocoon"
    const val API = "https://api.github.com/repos/$REPOSITORY/releases?per_page=30"
    const val WEB = "https://github.com/$REPOSITORY/releases"
    const val MAX_APK_BYTES = 512L * 1024 * 1024
    class InvalidRelease : IOException("Invalid GP release metadata")
    private val versionPattern = Regex(
        """(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:([a-z])|-beta([1-9][0-9]*))?"""
    )
    private val digestPattern = Regex("sha256:[0-9a-f]{64}")

    // GP's 1.0.2a followed 1.0.2. A re-upload of either must never supersede 1.0.3.
    private data class Version(
        val major: Int, val minor: Int, val patch: Int, val suffix: String, val beta: Int?
    ) : Comparable<Version> {
        override fun compareTo(other: Version) =
            compareValuesBy(this, other, Version::major, Version::minor, Version::patch,
                { it.beta == null }, Version::beta, Version::suffix)
    }

    private fun version(text: String): Version? {
        val parts = versionPattern.matchEntire(text)?.groupValues ?: return null
        return Version(
            parts[1].toIntOrNull() ?: return null,
            parts[2].toIntOrNull() ?: return null,
            parts[3].toIntOrNull() ?: return null,
            parts[4],
            if (parts[5].isEmpty()) null else parts[5].toIntOrNull() ?: return null
        )
    }

    private fun filename(name: String, solo: Boolean) =
        "Azahar-RF-GP-$name" + if (solo) "-Solo-arm64.apk" else "-arm64.apk"

    private fun JsonObject.field(key: String) = get(key) as? JsonPrimitive

    fun latest(json: String, installed: String, solo: Boolean, includeCandidates: Boolean): GpRelease? {
        var newest = requireNotNull(version(installed)) { "Invalid GP version: $installed" }
        var selected: GpRelease? = null
        var sawNewer = false
        for (item in Json.parseToJsonElement(json).jsonArray.filterIsInstance<JsonObject>()) {
            if (item.field("draft")?.booleanOrNull != false) continue
            val prerelease = item.field("prerelease")?.booleanOrNull ?: continue
            val tag = item.field("tag_name")?.content ?: continue
            if (!tag.startsWith("gp-v")) continue
            val name = tag.removePrefix("gp-v")
            val next = version(name) ?: continue
            val candidate = prerelease || next.beta != null
            if (candidate && !includeCandidates) continue
            if (next <= newest) continue

            sawNewer = true
            val filename = filename(name, solo)
            val assets = item["assets"] as? JsonArray ?: continue
            val apk = assets.filterIsInstance<JsonObject>().singleOrNull {
                it.field("name")?.content == filename
            } ?: continue
            val url = "$WEB/download/$tag/$filename"
            if (apk.field("state")?.content != "uploaded" ||
                apk.field("browser_download_url")?.content != url
            ) continue
            val digest = apk.field("digest")?.content ?: continue
            if (!digestPattern.matches(digest)) continue
            val size = apk.field("size")?.longOrNull ?: continue
            if (size !in 1..MAX_APK_BYTES) continue
            val notes = item.field("body")?.takeIf { it.isString }?.content.orEmpty().trim()
            selected = GpRelease(name, notes, candidate, url, size, digest.substringAfter(':'))
            newest = next
        }
        if (sawNewer && selected == null) throw InvalidRelease()
        return selected
    }

    // Public, unauthenticated GitHub HTML only. Read release headers, never links in notes.
    // Require an explicit Latest badge for the stable channel. Treat every other release
    // as a candidate, including a beta accidentally marked Latest.
    private val section = Regex("""<section id="release-gp-v([^"]{1,64})""" + "\"")
    private val rowDigest = Regex(""">sha256:([0-9a-f]{64})</span>""")

    fun fromWeb(
        page: String, installed: String, solo: Boolean, includeCandidates: Boolean,
        assets: (String) -> String, sizeOf: (String) -> Long
    ): GpRelease? {
        var newest = requireNotNull(version(installed))
        var chosen: String? = null
        var candidate = false
        var hasLatest = false
        for (match in section.findAll(page)) {
            val name = match.groupValues[1]
            val next = version(name) ?: continue
            val header = page.substring(match.range.first, minOf(page.length, match.range.first + 2048))
                .substringBefore("</section>").substringBefore("<relative-time")
            if (!header.contains("href=\"/$REPOSITORY/releases/tag/gp-v$name\"")) throw InvalidRelease()
            val latest = header.contains("href=\"/$REPOSITORY/releases/latest\"") &&
                header.contains(">Latest</span>") && !header.contains(">Pre-release</span>")
            if (latest) {
                if (hasLatest) throw InvalidRelease()
                hasLatest = true
            }
            val pre = !latest || next.beta != null
            if (next <= newest || (pre && !includeCandidates)) continue
            newest = next
            chosen = name
            candidate = pre
        }
        if (!hasLatest) throw InvalidRelease()
        val name = chosen ?: return null
        val tag = "gp-v$name"
        val path = "/$REPOSITORY/releases/download/$tag/" + filename(name, solo)
        val rows = assets("$WEB/expanded_assets/$tag").split("<li ")
        val row = rows.drop(1).map { it.substringBefore("</li>") }
            .singleOrNull { it.contains("href=\"$path\"") } ?: throw InvalidRelease()
        val sha = rowDigest.findAll(row).singleOrNull()?.groupValues?.get(1) ?: throw InvalidRelease()
        val url = "https://github.com$path"
        val size = sizeOf(url)
        if (size !in 1..MAX_APK_BYTES) throw InvalidRelease()
        return GpRelease(name, "", candidate, url, size, sha)
    }
}
