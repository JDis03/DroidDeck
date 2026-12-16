package com.droiddeck.launcher.stores.xbox

/**
 * What a failed Xbox launch preparation tells the player and the logs. Before (a player log, a player log) every failure became "Xbox
 * account service is unavailable. Sign in again and retry." with nothing logged; now the reason is the failure's own message
 * (the preparation's checks are already written for players, sign-in only where the account is the cause) and the log line
 * holds the class, message, cause chain, a short stack and the time it took.
 */
internal object XboxPrepareErrors {
    const val FRAMES = 6
    private const val REASON_MAX = 240

    class Failure(val reason: String, val log: String)

    fun failure(error: Throwable, elapsedMs: Long): Failure {
        val cause = unwrap(error)
        return Failure(reason(cause), "after %.1f s: %s".format(java.util.Locale.ROOT, elapsedMs / 1000.0, describe(cause)))
    }

    private fun unwrap(error: Throwable): Throwable {
        var current = error
        while ((current is java.util.concurrent.ExecutionException || current is java.lang.reflect.InvocationTargetException) &&
            current.cause != null && current.cause !== current) current = current.cause!!
        return current
    }

    private fun oneLine(text: String?): String = text.orEmpty().lineSequence().firstOrNull().orEmpty().trim()

    private fun reason(error: Throwable): String {
        val message = oneLine(error.message)
        val text = when (error) {
            is java.util.concurrent.TimeoutException -> "The Xbox backend did not finish preparing the game in time"
            is java.io.EOFException -> "The Xbox backend stopped before the game was ready" + if (message.isNotEmpty()) " ($message)" else ""
            is IllegalStateException, is IllegalArgumentException -> message.ifEmpty { error.javaClass.simpleName }
            else -> error.javaClass.simpleName + if (message.isNotEmpty()) ": $message" else ""
        }
        return if (text.length <= REASON_MAX) text else text.take(REASON_MAX - 3) + "..."
    }

    private fun describe(error: Throwable): String {
        val parts = mutableListOf<String>()
        val seen = HashSet<Throwable>()
        var current: Throwable? = error
        while (current != null && seen.add(current) && parts.size < 5) {
            val message = oneLine(current.message).take(300)
            parts += (if (parts.isEmpty()) "" else "caused by ") + current.javaClass.simpleName + if (message.isNotEmpty()) ": $message" else ""
            current = current.cause
        }
        val frames = error.stackTrace.take(FRAMES).joinToString(" ") { "at ${it.className}.${it.methodName}:${it.lineNumber}" }
        return parts.joinToString("; ") + if (frames.isNotEmpty()) " | $frames" else ""
    }
}
