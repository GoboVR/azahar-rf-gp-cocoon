// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.model

import android.content.Intent
import android.net.Uri
import android.os.Parcelable
import androidx.core.net.toUri
import java.io.File
import java.io.IOException
import java.util.HashSet
import java.util.UUID
import kotlinx.parcelize.IgnoredOnParcel
import kotlinx.parcelize.Parcelize
import kotlinx.serialization.Serializable
import kotlinx.serialization.Transient
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.activities.EmulationActivity
import org.citra.citra_emu.utils.BuildUtil

@Parcelize
@Serializable
class Game(
    val valid: Boolean = false,
    val title: String = "",
    val description: String = "",
    val path: String = "",
    val titleId: Long = 0L,
    val mediaType: MediaType = MediaType.GAME_CARD,
    val company: String = "",
    val regions: String = "",
    val isInstalled: Boolean = false,
    val isSystemTitle: Boolean = false,
    val isVisibleSystemTitle: Boolean = false,
    val isInsertable: Boolean = false,
    val icon: IntArray? = null,
    val fileType: String = "",
    val isCompressed: Boolean = false,
    val filename: String
) : Parcelable {
    @IgnoredOnParcel
    @Transient
    private val historyId = UUID.nameUUIDFromBytes("$isInstalled:${mediaType.value}:$path".toByteArray())
    val keyAddedToLibraryTime get() = "${historyId}_AddedToLibraryTime"
    val keyLastPlayedTime get() = "${historyId}_LastPlayed"

    val launchIntent: Intent
        get() {
            var appUri: Uri
            if (isInstalled) {
                if (BuildUtil.isGooglePlayBuild) {
                    appUri = CitraApplication.documentsTree.getUri(path)
                } else {
                    val nativePath = NativeLibrary.getUserDirectory() + "/" + path
                    val nativeFile = File(nativePath)
                    if (!nativeFile.exists()) {
                        throw IOException(
                            "Attempting to create shortcut for an executable that doesn't exist: $nativePath"
                        )
                    }
                    appUri = Uri.fromFile(nativeFile)
                }
            } else {
                appUri = path.toUri()
            }
            return Intent(CitraApplication.appContext, EmulationActivity::class.java).apply {
                action = Intent.ACTION_VIEW
                data = appUri
            }
        }

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is Game) return false
        return path == other.path && titleId == other.titleId && mediaType == other.mediaType &&
            isInstalled == other.isInstalled && valid == other.valid && filename == other.filename &&
            title == other.title && description == other.description && company == other.company &&
            regions == other.regions && fileType == other.fileType && isCompressed == other.isCompressed &&
            isSystemTitle == other.isSystemTitle && isVisibleSystemTitle == other.isVisibleSystemTitle &&
            isInsertable == other.isInsertable && icon.contentEquals(other.icon)
    }

    // Hash the library identity without walking the icon pixels.
    override fun hashCode(): Int =
        31 * (31 * path.hashCode() + mediaType.value) + isInstalled.hashCode()

    enum class MediaType(val value: Int) {
        NAND(0),
        SDMC(1),
        GAME_CARD(2);

        companion object {
            fun fromInt(value: Int): MediaType? = MediaType.entries.find { it.value == value }
        }
    }

    // Two copies can share both a title ID and a user-provided shortcut label.
    internal fun shortcutId(label: String): String =
        UUID.nameUUIDFromBytes("$isInstalled:$path\u0000$label".toByteArray()).toString()

    companion object {
        const val REGION_ENCRYPTED = "Encrypted metadata"

        val extensions: Set<String> = HashSet(
            listOf(
                "3dsx", "app", "axf", "cci", "cxi", "elf", "cia", "zcia",
                "z3dsx", "zcci", "zcxi", "bcci", "bcxi", "3ds", "z3ds"
            )
        )
    }
}
