// Licensed under GPLv2 or any later version
package org.citra.citra_emu.features.updatechecker

import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import kotlin.io.path.createTempDirectory
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.runBlocking

private class Reply(
    url: String, val status: Int, val bytes: ByteArray = byteArrayOf(),
    val range: String? = null, val size: Long = bytes.size.toLong()
) : HttpURLConnection(URL(url)) {
    var closed = false
    override fun disconnect() { closed = true }
    override fun connect() {}
    override fun usingProxy() = false
    override fun getResponseCode() = status
    override fun getContentLengthLong() = size
    override fun getHeaderField(name: String) = if (name == "Content-Range") range else null
    override fun getInputStream() = bytes.inputStream()
}

private fun ByteArray.hash() = MessageDigest.getInstance("SHA-256").digest(this)
    .joinToString("") { "%02x".format(it) }

fun main(args: Array<String>) = runBlocking {
    val root = createTempDirectory("gp-update").toFile()
    try {
        val bytes = ByteArray(131072) { (it * 19).toByte() }
        val sha = bytes.hash()
        val release = GpRelease("1.0.3", "", false, GpReleases.WEB + "/download/test", 131072, sha)
        val prefix = bytes.copyOf(4000)
        val tail = bytes.copyOfRange(4000, bytes.size)
        val part = File(root, "$sha.part")
        val url = release.apkUrl
        fun ok() = Reply(url, 200, bytes)
        val chunks = mutableListOf<Reply>()
        val requests = mutableListOf<Reply>()
        val fetcher = GpTransport("1.0.2", {
            check(it == url)
            chunks.removeAt(0).also { reply -> requests += reply }
        }, {})
        suspend fun fetch() = fetcher.fetch(root, release) { _, _ -> }.readBytes()
        fun partial(range: String = "bytes 4000-131071/131072") = Reply(url, 206, tail, range)
        chunks += Reply(url, 200, prefix, size = release.apkSize)
        chunks += partial()
        check(fetch().contentEquals(bytes))
        check(requests.last().getRequestProperty("Range") == "bytes=4000-")
        check(requests.all { it.closed && it.getRequestProperty("Accept-Encoding") == "identity" })

        for (bad in listOf(partial("bytes 0-127071/131072"), partial("bytes 4000-131071/131073"),
            Reply(url, 416))) {
            part.writeBytes(prefix)
            chunks += listOf(bad, ok())
            check(fetch().contentEquals(bytes))
            check(requests.last().getRequestProperty("Range") == null)
        }
        part.writeBytes(prefix)
        chunks += ok() // server ignores Range
        check(fetch().contentEquals(bytes))
        part.writeBytes(ByteArray(4000))
        chunks += listOf(partial(), ok())
        check(fetch().contentEquals(bytes))
        check(requests.last().getRequestProperty("Range") == null)
        part.writeBytes(bytes)
        check(fetch().contentEquals(bytes))
        part.writeBytes(prefix)
        repeat(3) { chunks += Reply(url, 503) }
        check(runCatching { fetch() }.exceptionOrNull() is IOException && part.length() == 4000L)
        chunks += partial()
        val restarted = GpTransport("1.0.2", { chunks.removeAt(0) }, {})
        check(restarted.fetch(root, release) { _, _ -> }.readBytes().contentEquals(bytes))
        for (bad in listOf(ByteArray(bytes.size), bytes + 1.toByte())) {
            chunks += Reply(url, 200, bad, size = -1)
            check(runCatching { fetch() }.exceptionOrNull() is GpTransport.WrongFile)
            check(!part.exists() && root.listFiles().orEmpty().none { it.extension == "apk" })
        }
        val cancelled = GpTransport("1.0.2", { Reply(it, 200, prefix, size = -1) },
            { throw CancellationException() })
        check(runCatching { cancelled.fetch(root, release) { _, _ -> } }
            .exceptionOrNull() is CancellationException && part.length() == 4000L)
        val replacement = bytes.reversedArray()
        chunks += Reply(url, 200, replacement)
        fetcher.fetch(root, release.copy(apkSha256 = replacement.hash())) { _, _ -> }
        check(requests.last().getRequestProperty("Range") == null && !part.exists())
        println("Resume, retry budget, cancellation, restart, corrupt prefix, replacement and 200/206/416 passed")

        val web = GpReleases.WEB
        val path = web.removePrefix("https://github.com")
        fun page(v: String, stable: Boolean) =
            """<section id="release-gp-v$v"><a href="$path/tag/gp-v$v">GP</a>""" +
                (if (stable) """<a href="$path/latest"><span>Latest</span></a>"""
                 else "<span>Pre-release</span>") + "</section>"
        val html = page("1.1.0-beta4", false) + page("1.0.3", true)
        fun row(name: String) =
            """<li class="Box-row"><a href="$name">apk</a><span>sha256:$sha</span></li>"""
        for (status in listOf(403, 429, 503)) {
            for (solo in listOf(false, true)) {
                var count = 0
                val calls = mutableListOf<Reply>()
                val transport = GpTransport("1.0.2", { u ->
                    val reply = when {
                        u == GpReleases.API -> { count++; Reply(u, status) }
                        u == web -> Reply(u, 200, html.toByteArray())
                        u.startsWith("$web/expanded_assets/") -> {
                            val v = u.substringAfterLast("gp-v")
                            val base = "$path/download/gp-v$v/Azahar-RF-GP-$v"
                            Reply(u, 200, (row("$base-Solo-arm64.apk") + row("$base-arm64.apk")).toByteArray())
                        }
                        else -> Reply(u, 206, byteArrayOf(1), "bytes 0-0/131072")
                    }
                    calls += reply
                    reply
                })
                for (pre in listOf(false, true)) {
                    val selected = checkNotNull(transport.check(solo, pre))
                    check(selected.name == if (pre) "1.1.0-beta4" else "1.0.3")
                    check(selected.candidate == pre && selected.apkUrl.contains("-Solo-") == solo)
                    check(calls.last().getRequestProperty("Range") == "bytes=0-0")
                }
                check(count == if (status == 503) 2 else 1)
                check(calls.all { it.closed })
            }
        }
        val badAsset = row("$path/download/gp-v1.0.3/Azahar-RF-GP-1.0.3-arm64.apk")
        for (bad in listOf("",badAsset + badAsset,badAsset.replace(sha,"0"),badAsset.replace("GP-","RF-"))) {
            check(runCatching {
                GpReleases.fromWeb(html,"1.0.2",false,false,{bad},{131072})
            }.exceptionOrNull() is GpReleases.InvalidRelease)
        }
        val blocked = GpTransport("1.0.2", { Reply(it, 429) })
        check(runCatching { blocked.check(false, false) }.exceptionOrNull() is GpTransport.RateLimited)
        println("API cooldown, page fallback, channels, malformed listings and both packages passed")
        if (args.isNotEmpty()) {
            val dir = File(args[0])
            val snapshot = dir.resolve("releases.txt").readText()
            val api = dir.resolve("../gp110b3/update-check-live.json").readText()
            for (solo in listOf(false,true)) {
                val reference = checkNotNull(GpReleases.latest(api,"1.0.2",solo,true))
                val actual = GpReleases.fromWeb(snapshot,"1.0.2",solo,true,
                    { dir.resolve("releases-expanded_assets-gp-v1.0.3.txt").readText() },
                    { reference.apkSize })
                check(reference.copy(notes="") == actual)
                check(GpReleases.fromWeb(snapshot,"1.1.0-beta4",solo,true,{error("asset")},{0}) == null)
                check(runCatching {
                    GpReleases.latest(api.replace(reference.apkSha256,"bad"),"1.0.2a",solo,false)
                }.exceptionOrNull() is GpReleases.InvalidRelease)
            }
            println("Captured public GitHub API and HTML agree for normal and Solo")
        }
    } finally {
        root.deleteRecursively()
    }
}
