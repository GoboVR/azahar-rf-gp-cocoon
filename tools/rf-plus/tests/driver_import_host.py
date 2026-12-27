"""Exercise GP driver storage with JVM files and a simulated document provider."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile


def main(gradle):
    lib = Path(gradle) / "lib"
    stdlib = next(lib.glob("kotlin-stdlib-[0-9]*.jar"))
    utils = Path(__file__).resolve().parents[3] / "src/android/app/src/main/java/org/citra/citra_emu/utils"
    source = (utils / "GpuDriverHelper.kt").read_text(encoding="utf8")
    identity = source[source.index("    private fun sourceId("):source.index("    private data class Active(")]
    start = source.index("    fun copyDriverToExternalStorage(")
    copy = source[start:source.index("\n    }", start) + 6]
    with tempfile.TemporaryDirectory() as tmp:
        kt = Path(tmp) / "ImportTest.kt"
        jar = Path(tmp) / "test.jar"
        kt.write_text(TEST + identity + copy, encoding="utf8")
        subprocess.run(["java", "-cp", lib / "*", "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
                        "-no-stdlib", "-no-reflect", "-cp", stdlib, kt, "-d", jar], check=True)
        subprocess.run(["java", "-cp", str(stdlib) + os.pathsep + str(jar), "ImportTestKt", tmp],
                       check=True, timeout=30)


TEST = r'''
import java.io.*
import java.nio.file.Files
import java.util.UUID

typealias GpuDriverMetadata = String
fun getMetadataFromZip(s: InputStream) = s.bufferedReader().use { it.readText() }
fun isValidPackage(metadata: String) = metadata.isNotEmpty()
fun initializeDirectories() {}
lateinit var driverStoragePath: DocumentFile

class Uri(val file: File, val scheme: String) {
    val path: String? = file.path
    val lastPathSegment = file.name
    val authority = "com.android.externalstorage.documents"
    override fun toString() = "$scheme://$file"
    fun inputStream() = file.inputStream()
}
object PermissionsHandler { val citraDirectory = Uri(File("primary:Games"), "content") }
object DocumentsContract {
    fun getTreeDocumentId(tree: Uri) = tree.file.path
    fun buildDocumentUriUsingTree(tree: Uri, id: String) = Uri(File(id), tree.scheme)
}
class DocumentFile(val uri: Uri) {
    companion object { fun fromFile(f: File) = DocumentFile(Uri(f, "file")) }
    fun createFile(type: String, name: String): DocumentFile? =
        DocumentFile(Uri(File(uri.file, name), "content"))
    fun inputStream() = uri.inputStream()
    fun outputStream() = object: FileOutputStream(uri.file) {
        override fun write(b: ByteArray, off: Int, len: Int) {
            super.write(b, off, len)
            if (interruptWrite) throw IOException("simulated provider failure")
        }
    }
    fun delete() = uri.file.delete()
}
var interruptWrite = false

fun main(args: Array<String>) {
    val raw = Uri(File("Games/gpu_drivers/A.zip"), "file")
    val legacy = Uri(File("primary:Games/gpu_drivers/A.zip"), "content")
    check(matchesSource(sourceId(legacy), raw))
    check(matchesSource(sourceId(raw), raw))
    check(matchesSource(null, raw))
    check(!matchesSource(sourceId(legacy), Uri(File("Games/gpu_drivers/B.zip"), "file")))
    check(!matchesSource(sourceId(Uri(File("primary:Other/gpu_drivers/A.zip"), "content")), raw))
    for (scheme in listOf("file", "content")) {
        val root = File(args.single(), scheme).apply { mkdir() }
        val dir = File(root, "drivers").apply { mkdir() }
        driverStoragePath = DocumentFile(Uri(dir, scheme))
        val old = File(dir, "driver.zip").apply { writeText("old") }
        val src = Uri(File(root, "driver.zip"), "content")
        fun unchanged() = check(dir.listFiles()!!.single() == old && old.readText() == "old")
        check(runCatching { copyDriverToExternalStorage(src, "A") }.exceptionOrNull() is IOException)
        unchanged()
        src.file.writeText("A")
        interruptWrite = true
        check(runCatching { copyDriverToExternalStorage(src, "A") }.exceptionOrNull() is IOException)
        interruptWrite = false
        unchanged()
        check(copyDriverToExternalStorage(src, "B") == null)
        unchanged()
        val a = checkNotNull(copyDriverToExternalStorage(src, "A")).uri.file
        src.file.writeText("B")
        val b = checkNotNull(copyDriverToExternalStorage(src, "B")).uri.file
        check(dir.listFiles()!!.size == 3 && old.readText() == "old")
        check(old.delete() && a.readText() == "A" && b.readText() == "B")
        println("PASS $scheme missing input, interrupted write, rejected metadata, duplicate names, pending removal")
    }
}
'''


if __name__ == "__main__":
    main(*sys.argv[1:])
