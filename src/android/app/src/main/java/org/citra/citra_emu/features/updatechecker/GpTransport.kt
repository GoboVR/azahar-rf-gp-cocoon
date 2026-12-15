// Licensed under GPLv2 or any later version
package org.citra.citra_emu.features.updatechecker

import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive

internal class GpTransport(
    private val installed: String,
    private val connect: (String) -> HttpURLConnection = { URL(it).openConnection() as HttpURLConnection },
    private val waitBeforeRetry: suspend (Long) -> Unit = { delay(it) }
) {
    class RateLimited(cause: IOException) : IOException("GitHub rate limit", cause)
    class WrongFile : IOException("Invalid APK data")
    private class HttpError(val status: Int) : IOException("GitHub HTTP $status")
    private var skipApiUntil = 0L

    private fun open(url: String, range: String? = null) = connect(url).apply {
        connectTimeout = 15_000
        readTimeout = 15_000
        instanceFollowRedirects = true
        useCaches = false
        setRequestProperty("User-Agent", "Azahar-RF-GP/$installed (Android)")
        setRequestProperty("Accept-Encoding", "identity")
        if (range != null) setRequestProperty("Range", range)
    }

    private fun text(url: String): String {
        val connection = open(url)
        try {
            val api = url == GpReleases.API
            if (api) connection.setRequestProperty("Accept", "application/vnd.github+json")
            val status = connection.responseCode
            if (api && (status == 403 || status == 429)) {
                val now = System.currentTimeMillis() / 1000
                val seconds = connection.getHeaderField("Retry-After")?.toLongOrNull()
                    ?: connection.getHeaderField("X-RateLimit-Reset")?.toLongOrNull()?.minus(now)
                    ?: 60L
                skipApiUntil = now + seconds.coerceIn(60, 3600)
            }
            if (status != 200) throw HttpError(status)
            return connection.inputStream.use { input ->
                val bytes = ByteArrayOutputStream()
                val buffer = ByteArray(16 * 1024)
                while (true) {
                    val n = input.read(buffer)
                    if (n < 0) break
                    if (bytes.size() + n > 4 * 1024 * 1024) throw GpReleases.InvalidRelease()
                    bytes.write(buffer, 0, n)
                }
                bytes.toString("UTF-8")
            }
        } finally {
            connection.disconnect()
        }
    }

    private fun apkSize(url: String): Long {
        // GitHub's asset page rounds sizes to MB. Never infer the byte count from it.
        val c = open(url, "bytes=0-0")
        try {
            return when (val status = c.responseCode) {
                206 -> c.getHeaderField("Content-Range")?.takeIf { it.startsWith("bytes 0-0/") }
                    ?.substringAfter('/')?.toLongOrNull() ?: throw GpReleases.InvalidRelease()
                200 -> c.contentLengthLong
                else -> throw HttpError(status)
            }
        } finally {
            c.disconnect()
        }
    }

    suspend fun check(solo: Boolean, includeCandidates: Boolean): GpRelease? {
        if (System.currentTimeMillis() / 1000 >= skipApiUntil) {
            val json = try {
                text(GpReleases.API)
            } catch (e: IOException) {
                if (e is GpReleases.InvalidRelease) throw e
                null
            }
            if (json != null) {
                // Never work around an invalid digest or URL in a successful API response.
                try {
                    return GpReleases.latest(json, installed, solo, includeCandidates)
                } catch (_: IllegalArgumentException) {
                    throw GpReleases.InvalidRelease()
                }
            }
        }
        currentCoroutineContext().ensureActive()
        try {
            return GpReleases.fromWeb(
                text(GpReleases.WEB), installed, solo, includeCandidates, ::text, ::apkSize
            )
        } catch (e: IOException) {
            if (System.currentTimeMillis() / 1000 < skipApiUntil) throw RateLimited(e)
            throw e
        }
    }

    // Only one download is active. The cache is private to this application ID. A changed
    // release asset gets a new path even if a maintainer reuses the same tag and filename.
    suspend fun fetch(
        directory: File, release: GpRelease, progress: (Long, Long) -> Unit
    ): File {
        require(release.apkSha256.matches(Regex("[0-9a-f]{64}")))
        require(release.apkSize in 1..GpReleases.MAX_APK_BYTES)
        if (!directory.isDirectory && !directory.mkdirs()) throw IOException("Update cache unavailable")
        val part = File(directory, release.apkSha256 + ".part")
        val apk = File(directory, release.apkSha256 + ".apk")
        directory.listFiles()?.filter { it.isFile && it != part }?.forEach { it.delete() }
        val total = release.apkSize
        for (attempt in 0..2) {
            currentCoroutineContext().ensureActive()
            if (part.length() > total) discard(part)
            val offset = part.length()
            try {
                if (offset < total) transfer(release, part, offset, progress)
                if (part.length() != total) throw IOException("Incomplete APK")
                if (sha256(part) != release.apkSha256) {
                    discard(part)
                    // A corrupted saved prefix can only be repaired by a complete fresh download.
                    if (offset > 0 && attempt < 2) continue
                    throw WrongFile()
                }
                currentCoroutineContext().ensureActive()
                if (!part.renameTo(apk)) throw IOException("Cannot finalize APK")
                return apk
            } catch (e: IOException) {
                currentCoroutineContext().ensureActive()
                if (e is WrongFile || attempt == 2 ||
                    (e is HttpError && e.status != 408 && e.status !in 500..599)
                ) throw e
                waitBeforeRetry(1000L shl attempt)
            }
        }
        error("Unreachable")
    }

    private fun discard(file: File) {
        if (file.exists() && !file.delete()) throw IOException("Cannot reset APK")
    }

    private suspend fun transfer(
        release: GpRelease, part: File, offset: Long, progress: (Long, Long) -> Unit
    ) {
        val total = release.apkSize
        val c = open(release.apkUrl, if (offset == 0L) null else "bytes=$offset-")
        try {
            val status = c.responseCode
            val append = when {
                status == 200 -> false // Range ignored. Truncate before writing any response bytes.
                status == 206 && offset > 0 &&
                    c.getHeaderField("Content-Range") == "bytes $offset-${total - 1}/$total" -> true
                offset > 0 && (status == 206 || status == 416) -> {
                    discard(part)
                    throw IOException("Invalid byte range")
                }
                else -> throw HttpError(status)
            }
            var done = if (append) offset else 0L
            if (c.contentLengthLong >= 0 && c.contentLengthLong != total - done) throw WrongFile()
            if (append && part.length() != offset) throw IOException("Update cache changed")
            progress(done, total)
            var last = done
            c.inputStream.use { input ->
                java.io.FileOutputStream(part, append).use { output ->
                    val buffer = ByteArray(65536)
                    while (true) {
                        currentCoroutineContext().ensureActive()
                        val count = input.read(buffer)
                        if (count < 0) break
                        if (count > total - done) throw WrongFile()
                        output.write(buffer, 0, count)
                        done += count
                        if (done == total || done - last >= 524288) {
                            last = done
                            progress(done, total)
                        }
                    }
                }
            }
        } catch (e: WrongFile) {
            discard(part)
            throw e
        } finally {
            c.disconnect()
        }
    }

    private suspend fun sha256(file: File): String {
        val md = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buffer = ByteArray(65536)
            while (true) {
                currentCoroutineContext().ensureActive()
                val n = input.read(buffer)
                if (n < 0) break
                md.update(buffer, 0, n)
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }
}
