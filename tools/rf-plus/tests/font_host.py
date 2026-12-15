"""Exercise GameFonts and FontArchive on the JVM using a temporary document tree.
The native stub accepts the 20-byte test font plus its 128-byte shared header.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

test = Path(__file__).resolve().parent
utils = test.parents[2] / "src/android/app/src/main/java/org/citra/citra_emu/utils"
lib = Path(sys.argv[1]).resolve() / "lib"
stdlib = next(lib.glob("kotlin-stdlib-[0-9]*.jar"))
fixture = (test / "CustomizationTest.kt").read_text(encoding="utf-8")
fixture = fixture[fixture.index("private fun fontTitle"):fixture.index("fun main()")]
fixture = fixture.replace("fontTitle()", "fontTitle(name: String)").replace('"cbf_std.bcfnt.lz"', 'name')

stubs = {
    "AtomicFile": """package android.util
import java.io.*
class AtomicFile(val baseFile:File) {
 fun startWrite()=baseFile.outputStream()
 fun finishWrite(f:FileOutputStream)=f.close()
 fun failWrite(f:FileOutputStream)=f.close()
 fun delete()=Unit
}
""",
    "Context": """package android.content
import java.io.File
import android.net.Uri
class Context {
 companion object { const val MODE_PRIVATE=0 }
 val contentResolver = Resolver()
 val noBackupFilesDir=File(".")
 private val prefs=Prefs()
 fun getSharedPreferences(n:String,m:Int)=prefs
}
class Prefs {
 val all=mutableMapOf<String,Any>()
 fun edit()=this
 fun remove(s:String)=apply{all.remove(s)}
 fun commit()=true
 fun contains(s:String)=s in all
 fun getString(s:String,d:String?)=all[s] as? String ?: d
 fun putString(s:String,v:String)=apply{all[s]=v}
}
class Resolver { fun openInputStream(uri:Uri):java.io.InputStream?=File(uri.path).inputStream() }
""",
    "File": """package androidx.documentfile.provider
import android.net.Uri
import android.content.Context
import java.io.File
class DocumentFile(val f:File) {
 companion object { fun fromTreeUri(c:Context,u:Uri):DocumentFile?=DocumentFile(File(u.path)) }
 fun canRead()=f.canRead()
 val uri get()=Uri(f.path)
 val name:String? get()=f.name
 val isDirectory get()=f.isDirectory
 val isFile get()=f.isFile
 fun listFiles()=f.listFiles().orEmpty().map(::DocumentFile)
 fun findFile(n:String)=listFiles().find{it.name==n}
}
""",
    "Native": """package org.citra.citra_emu
object NativeLibrary { fun validateSharedFont(b:ByteArray)=b.size==148 }
object CitraApplication { val appContext=android.content.Context() }
""",
    "Uri": """package android.net
data class Uri(val path:String)
""",
    "Probe": """package org.citra.citra_emu.utils
import android.net.Uri
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
object PermissionsHandler {
    var citraDirectory = Uri(File(System.getProperty("java.io.tmpdir"), "test-tree").path)
}
object SharedFont { fun read(c: android.content.Context, imported: Boolean): ByteArray? = null }
""" + fixture + """
fun main() {
    val root = File(PermissionsHandler.citraDirectory.path, "MyPack/nand/title/0004009b")
    val china = File(root, "00014102/content/00000001.app")
    china.parentFile.mkdirs()
    china.writeBytes(fontTitle("cbf_zh-Hans-CN.bcfnt.lz"))
    val pack = GameFonts.discover().single()
    check(pack.region == 2)
    val auto = pack.id.removePrefix("nand:2:")
    check(!GameFonts.select(1, auto))
    check(GameFonts.select(1, pack.id) && GameFonts.mode(1) == 3)
    for (region in 1..4) check(GameFonts.read(1, region)?.get(4)?.toInt() == 2)
    check(!GameFonts.select(1, "nand:3:" + auto))
    check(GameFonts.selection(1) == pack.id && GameFonts.mode(2) == -1)
    val standard = File(root, "00014002/content/00000002.app")
    standard.parentFile.mkdirs()
    standard.writeBytes(fontTitle("cbf_std.bcfnt.lz"))
    check(GameFonts.discover().map { it.id } == listOf(auto, pack.id))
    check(GameFonts.select(2, auto))
    check(GameFonts.read(2, 1)?.get(4)?.toInt() == 1)
    check(GameFonts.read(2, 2)?.get(4)?.toInt() == 2)
    check(GameFonts.read(2, 3)?.get(4)?.toInt() == 1)
    china.writeBytes(byteArrayOf(1, 2))
    check(GameFonts.read(1, 1) == null)
    check(GameFonts.read(2, 2)?.get(4)?.toInt() == 1)
    PermissionsHandler.citraDirectory = Uri(root.path)
    check(GameFonts.read(2, 1) == null && GameFonts.selection(2) == auto)
    println("PASS pinned NAND, auto region, missing/corrupt font and game/directory isolation")
}
"""
}

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    files = [utils / "GameFonts.kt", utils / "FontArchive.kt"]
    for name, content in stubs.items():
        path = base / (name + ".kt")
        path.write_text(content, encoding="utf-8")
        files.append(path)
    jar = base / "font.jar"
    subprocess.run(["java", "-cp", lib / "*", "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
                    "-no-stdlib", "-no-reflect", "-cp", stdlib, *files, "-d", jar], check=True)
    subprocess.run(["java", "-Djava.io.tmpdir=" + tmp, "-cp", os.pathsep.join(map(str, [jar, stdlib])),
                    "org.citra.citra_emu.utils.ProbeKt"], check=True)
