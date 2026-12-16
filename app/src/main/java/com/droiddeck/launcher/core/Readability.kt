package com.droiddeck.launcher.core

/**
 * What this phone let the app read, probe by probe (LOG-DESIGN G12). Every source the session logs from (cpufreq, the GPU
 * clock, thermal status and headroom, thermal zones, the boot id, logcat, Android's exit records) says here whether it
 * answered, refused (with the path or API and the error) or does not exist on this phone, so a log that lacks a number says
 * why instead of leaving a silent gap. device.txt lists it at the session's end ("What this phone did not let us read").
 * The newest state of a probe wins. Only the app's own reads land here, never a value.
 */
object Readability {
    enum class State { OK, REFUSED, ABSENT }

    data class Entry(val probe: String, val state: State, val detail: String)

    private val entries = LinkedHashMap<String, Entry>()

    @Synchronized
    fun ok(probe: String, detail: String = "") = put(Entry(probe, State.OK, detail))

    @Synchronized
    fun refused(probe: String, detail: String) = put(Entry(probe, State.REFUSED, detail))

    @Synchronized
    fun absent(probe: String, detail: String) = put(Entry(probe, State.ABSENT, detail))

    private fun put(e: Entry) {
        entries.remove(e.probe)
        entries[e.probe] = e
    }

    @Synchronized
    fun snapshot(): List<Entry> = entries.values.toList()

    /** A new session starts with an empty list: what the last one could read is in its own device.txt. */
    @Synchronized
    fun reset() = entries.clear()

    /** The device.txt section: the refused and missing sources with why, then the ones that answered. */
    fun section(list: List<Entry> = snapshot()): String {
        val b = StringBuilder()
        val title = "What this phone did not let us read"
        b.append('\n').append(title).append('\n').append("-".repeat(title.length)).append('\n')
        val missing = list.filter { it.state != State.OK }
        if (list.isEmpty()) b.append("(no source was probed in this session)\n")
        else if (missing.isEmpty()) b.append("nothing: every source the session tried answered\n")
        for (e in missing) {
            b.append(e.probe).append(": ").append(if (e.state == State.REFUSED) "refused" else "not on this phone")
            if (e.detail.isNotEmpty()) b.append(" (").append(e.detail).append(')')
            b.append('\n')
        }
        val read = list.filter { it.state == State.OK }
        if (read.isNotEmpty()) {
            b.append("Read: ").append(read.joinToString(", ") { e -> e.probe + if (e.detail.isNotEmpty()) " (${e.detail})" else "" }).append('\n')
        }
        return b.toString()
    }

    /** How a failed read is named: the exception's class and message, without the stack. */
    fun why(e: Throwable): String = (e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName).take(160)
}
