// Licensed under GPLv2 or any later version. See misc/licenses/gplv2.txt.
package org.citra.citra_emu.utils

internal data class CiaItem(
    val uri: String,
    val filename: String,
    val info: String,
    val problem: String = ""
) {
    private val fields = info.split('|', limit = 5)
    val tid = fields.first()
    val version = fields.getOrNull(1)?.toIntOrNull() ?: -1
    val bytes = fields.getOrNull(2)?.toLongOrNull() ?: 0L
    val installed = fields.getOrNull(3)?.toIntOrNull() ?: -1
    private val label = fields.getOrNull(4).orEmpty()
    private val stamp = label.substringBefore('|', "")
        .takeIf { it.startsWith("sha256:") && it.length == 71 }
    val name = (if (stamp == null) label else label.substringAfter('|'))
        .ifBlank { filename.substringAfterLast('/') }
    val valid = fields.size == 5 && tid.length == 16 && version >= 0 && bytes > 0
    val identity = "$tid|$version|$bytes|${stamp.orEmpty()}"
    val kind = when (tid.take(8)) {
        "00040000" -> 0
        "0004000E" -> 1
        "0004008C" -> 2
        else -> 3
    }
    val group = if (kind < 3) tid.takeLast(8) else tid
    // Preserve all 32 low bits, including regional and variation identifiers.
    val addOnProgramId: Long?
        get() = if (valid && kind in 1..2) ("00040000" + group).toLongOrNull(16) else null
    var note = ""
    var selected = false
}

internal object CiaPlan {
    val extensions = setOf("cia", "zcia")
    fun accepts(name: String) = name.substringAfterLast('.', "").lowercase() in extensions

    fun prepare(input: List<CiaItem>): List<CiaItem> {
        val sorted = input.sortedWith(
            compareBy<CiaItem> { !it.valid }.thenBy { it.group }.thenBy { it.kind }
                .thenByDescending { it.version }.thenByDescending { it.bytes }.thenBy { it.filename }
        )
        val conflicts = sorted.filter { it.valid && it.kind == 2 }
            .groupBy { it.tid to it.version }
            .filterValues { group -> group.distinctBy { it.identity }.size > 1 }.keys
        val best = mutableMapOf<String, Int>()
        for (item in sorted) {
            if (!item.valid) continue
            val other = best.putIfAbsent(item.tid, item.version)
            item.note = when {
                (item.tid to item.version) in conflicts -> "alternatives"
                item.installed == -2 -> "unknown"
                item.installed > item.version -> "downgrade"
                item.installed == item.version -> "installed"
                other == item.version -> "duplicate"
                other != null -> "older"
                item.installed >= 0 -> "upgrade"
                else -> ""
            }
            item.selected = other == null && item.installed != -2 &&
                item.version > item.installed && item.note != "alternatives"
        }
        return sorted
    }

    // At most one package per title. Different DLC packs can have identical IDs and
    // versions, so leave alternatives visible and let the user explicitly pick one.
    fun select(items: List<CiaItem>, target: CiaItem, value: Boolean) {
        if (!target.valid) return
        if (value) items.filter { it.tid == target.tid }.forEach { it.selected = false }
        target.selected = value
    }

    fun sequence(items: List<CiaItem>) = items.filter { it.selected && it.valid }.sortedBy { it.kind }

    // Use an explicit stack so deeply nested trees cannot overflow the call stack.
    fun <T> walk(
        root: T,
        key: (T) -> String,
        check: () -> Unit,
        read: (T, (T) -> Unit) -> Unit
    ) {
        val pending = ArrayDeque<T>()
        val seen = HashSet<String>()
        pending.addLast(root)
        while (pending.isNotEmpty()) {
            check()
            val next = pending.removeLast()
            if (seen.add(key(next))) read(next) { pending.addLast(it) }
        }
    }
}
