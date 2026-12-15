// Licensed under GPLv3 or any later version
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import org.citra.citra_emu.overlay.BezelFiles
import org.citra.citra_emu.utils.FontArchive

private fun fontTitle(): ByteArray {
    val data = ByteArray(512 * 12)
    val b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
    b.putInt(0x100, 0x4843434e)
    b.put(0x18f, 4)
    b.putInt(0x1b0, 1)
    b.putInt(0x1b4, 11)
    val root = 512 + 4096
    b.putInt(root, 40)
    b.putInt(root + 12, 40)
    b.putInt(root + 28, 64)
    b.putInt(root + 32, 128)
    b.putInt(root + 36, 192)
    val title = "cbf_std.bcfnt.lz".toByteArray(Charsets.UTF_16LE)
    b.putInt(root + 64 + 4, -1)
    b.putLong(root + 64 + 16, 11)
    b.putInt(root + 64 + 28, title.size)
    title.copyInto(data, root + 96)
    // 4 literals, then 16 bytes of backreferences at distance 4.
    byteArrayOf(17,20,0,0,8,67,70,78,84,-16,3).copyInto(data, root + 192)
    return data
}

fun main() {
    val bytes = fontTitle()
    val decoded = checkNotNull(FontArchive.extract(bytes, 1))
    check(String(decoded, 128, 20) == "CFNT".repeat(5))
    for (n in 0 until bytes.size step 17) check(FontArchive.extract(bytes.copyOf(n), 1) == null)
    val invalid = bytes.clone()
    invalid[0x18f] = 0
    check(FontArchive.extract(invalid, 1) == null)
    invalid[0x18f] = 4
    invalid[512+4096+192+10] = 100
    check(FontArchive.extract(invalid, 1) == null)
    val tmp = Files.createTempDirectory("gp-bezel").toFile()
    try {
        val files = BezelFiles.Target(tmp, "00123", "Example")
        check(files.select(null) == null)
        files.default.writeText("default")
        val group = files.group("g")
        check(group.parentFile.mkdirs())
        group.writeText("group")
        check(files.select(null) == files.default)
        BezelFiles.sidecar(group,"txt").writeText("\uFEFFExample\n")
        check(files.select(null) == group)
        check(files.game.parentFile.mkdirs())
        files.game.writeText("game")
        check(files.select(null) == files.game)
        check(files.select("group:g") == group && files.select("default") == files.default)
        check(files.select("group:../x") == files.default)
        val caps = tmp.resolve("group/Upper.PNG").apply { writeText("upper") }
        check(files.select("group:Upper")?.readText() == caps.readText())
        check(runCatching { files.group("../x") }.isFailure)
        check(runCatching {
            BezelFiles.copyLimited(ByteArray(100).inputStream(), tmp.resolve("tmp"), 99)
        }.isFailure)
        check(files.game.readText()=="game")
        val config = BezelFiles.sidecar(files.game, "ini").apply { writeText("original layout") }
        val failed = runCatching {
            BezelFiles.publishPng(files.game, false) {
                check(!config.exists())
                throw java.io.IOException("simulated PNG rename failure")
            }
        }
        check(failed.exceptionOrNull() is java.io.IOException)
        check(config.readText()=="original layout" && files.game.readText()=="game")
        check(BezelFiles.publishPng(files.game, true) { files.game.writeText("new") } == null)
        check(config.readText()=="original layout")
        val backup = BezelFiles.publishPng(files.game, false) { files.game.writeText("changed") }
        check(backup?.readText()=="original layout" && !config.exists())
        BezelFiles.publishPng(files.default, false) { files.default.writeText("default2") }
        check(files.select(null) == files.game && files.select("group:g") == group)
        check(files.select("default")?.readText()=="default2")
        check(BezelFiles.layout(true,1)!=BezelFiles.layout(false,1))
        check(BezelFiles.sample(8192,4096,2097152)==4)
        val ini = listOf("TOP_X=0","TOP_Y=0","TOP_WIDTH=400","TOP_HEIGHT=240",
            "BOTTOM_X=40","BOTTOM_Y=240","BOTTOM_WIDTH=320","BOTTOM_HEIGHT=240")
            .joinToString("\n") { "LANDSCAPE_" + it }
        val expected = intArrayOf(400,480,0,0,400,240,40,240,320,240)
        check(BezelFiles.coordinates(ini,false,400,480).contentEquals(expected))
        check(BezelFiles.coordinates(ini,true,400,480)==null)
        check(BezelFiles.coordinates(ini.replace("LANDSCAPE","PORTRAIT"),true,400,480).contentEquals(expected))
        check(BezelFiles.coordinates(ini.replace("40\nLANDSCAPE_BOTTOM_Y","90\nLANDSCAPE_BOTTOM_Y"),false,400,480)==null)
        check(BezelFiles.coordinates(ini.replace("WIDTH=400","WIDTH=2147483647"),false,400,480)==null)
        println("PASS font title extraction, truncations, invalid references, group priority, size limits, coordinates")
    } finally {
        tmp.deleteRecursively()
    }
}
