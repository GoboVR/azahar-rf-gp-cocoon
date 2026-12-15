// Licensed under GPLv2 or any later version
package org.citra.citra_emu.features.updatechecker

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
    private const val REPOSITORY = "GoboVR/azahar-rf-plus-cocoon"
    const val API = "https://api.github.com/repos/$REPOSITORY/releases?per_page=30"
    private val versionPattern = Regex("""(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)([a-z]?)""")
    private val digestPattern = Regex("sha256:[0-9a-f]{64}")

    // GP's 1.0.2a followed 1.0.2. A re-upload of either must never supersede 1.0.3.
    private data class Version(val major: Int, val minor: Int, val patch: Int, val suffix: String) :
        Comparable<Version> {
        override fun compareTo(other: Version) =
            compareValuesBy(this, other, Version::major, Version::minor, Version::patch, Version::suffix)
    }

    private fun version(text: String): Version? {
        val parts = versionPattern.matchEntire(text)?.groupValues ?: return null
        return Version(
            parts[1].toIntOrNull() ?: return null,
            parts[2].toIntOrNull() ?: return null,
            parts[3].toIntOrNull() ?: return null,
            parts[4]
        )
    }

    private fun JsonObject.field(key: String) = get(key) as? JsonPrimitive

    fun latest(json: String, installed: String, solo: Boolean, includeCandidates: Boolean): GpRelease? {
        var newest = requireNotNull(version(installed)) { "Invalid GP version: $installed" }
        var selected: GpRelease? = null
        for (item in Json.parseToJsonElement(json).jsonArray.filterIsInstance<JsonObject>()) {
            if (item.field("draft")?.booleanOrNull != false) continue
            val candidate = item.field("prerelease")?.booleanOrNull ?: continue
            if (candidate && !includeCandidates) continue
            val tag = item.field("tag_name")?.content ?: continue
            if (!tag.startsWith("gp-v")) continue
            val name = tag.removePrefix("gp-v")
            val next = version(name) ?: continue
            if (next <= newest) continue

            val suffix = if (solo) "-Solo-arm64.apk" else "-arm64.apk"
            val filename = "Azahar-RF-GP-$name$suffix"
            val assets = item["assets"] as? JsonArray ?: continue
            val apk = assets.filterIsInstance<JsonObject>().singleOrNull {
                it.field("name")?.content == filename
            } ?: continue
            val url = "https://github.com/$REPOSITORY/releases/download/$tag/$filename"
            if (apk.field("state")?.content != "uploaded" ||
                apk.field("browser_download_url")?.content != url
            ) continue
            val digest = apk.field("digest")?.content ?: continue
            if (!digestPattern.matches(digest)) continue
            val size = apk.field("size")?.longOrNull ?: continue
            if (size <= 0) continue
            val notes = item.field("body")?.takeIf { it.isString }?.content.orEmpty().trim()
            selected = GpRelease(name, notes, candidate, url, size, digest.substringAfter(':'))
            newest = next
        }
        return selected
    }
}
