package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.frontend.AutoComponents

/**
 * The session's start-failure guard and its default for new titles (steam-compatibility, compat-notice kind "install")
 * need a DroidDeck-Proton. When none is installed the guest asks here, and this decides with what only the app knows:
 *  - the player declined DroidDeck-Proton earlier: nothing is installed silently; a title that closed before showing
 *    anything ("failed") gets a one-tap prompt once, the default for new titles ("new") is not worth asking about;
 *  - otherwise the existing request file (ProtonExtras.enqueue, read by the session script at the next session start)
 *    is written, unless the network is offline or metered, or the phone saves power or is hot (the same check as the
 *    automatic Proton updates): the guest asks again in the next session, and the waiting move stays in
 *    steam-compatibility's state until the tool is there;
 *  - on mobile data, power saving or a hot phone, a title that closed asks the player once (PROMPT_WAITING): Install
 *    queues the download for the next start whatever the network, Not now waits for a better one. a player log (Galaxy A55 on
 *    cellular): Monster Hunter Stories closed 4 times with no frame and the only trace was "not requested: WAIT_NETWORK"
 *    in app.log, three times; the player had nothing to do. Offline there is nothing to ask: it waits, logged as a warning.
 */
object CompatInstall {
    enum class Outcome { INSTALLED, QUEUED, ALREADY_QUEUED, PROMPT, PROMPT_WAITING, WAIT_NETWORK, NOTHING }

    const val FAILED = "failed"
    const val KNOWN = "known"
    private const val PREFS = "compat-install"
    private const val REFUSED = "refused"

    private fun tool() = ProtonExtras.tools.first { it.id == ProtonExtras.OWN }

    private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun refused(context: Context, app: String): Boolean = app in (prefs(context).getStringSet(REFUSED, emptySet()) ?: emptySet())

    /** The player pressed "Not now" for this title: it is not asked about again. */
    fun refuse(context: Context, app: String) {
        val now = (prefs(context).getStringSet(REFUSED, emptySet()) ?: emptySet()) + app
        prefs(context).edit().putStringSet(REFUSED, now).apply()
    }

    fun request(context: Context, reason: String, app: String): Outcome {
        val own = tool()
        if (ProtonExtras.installedAll(context, own).isNotEmpty()) return Outcome.INSTALLED
        // a title that closed, or one the known-games table starts on DroidDeck-Proton (KNOWN), is worth one question
        val ask = (reason == FAILED || reason == KNOWN) && !refused(context, app)
        if (ProtonExtras.declined(context)) {
            return if (ask) Outcome.PROMPT else Outcome.NOTHING
        }
        // KNOWN-TOOL-INSTALL (a player log, mobile data through a VPN): a network that is not validated asks too; [Install] queues the
        // download for the next start whatever the network, and the session script's retries take it from there
        if (!AutoComponents.online(context)) return if (ask) Outcome.PROMPT_WAITING else Outcome.WAIT_NETWORK
        if (AutoComponents.unfavourable(context) && !MeteredDownloads.acceptedThisStart) return when {
            ProtonExtras.queued(context, own) -> Outcome.ALREADY_QUEUED
            ask -> Outcome.PROMPT_WAITING
            else -> Outcome.WAIT_NETWORK
        }
        if (ProtonExtras.queued(context, own)) return Outcome.ALREADY_QUEUED
        ProtonExtras.enqueue(context, own)
        return Outcome.QUEUED
    }

    /** Why a request waits, for the log line (it said 'offline' for every wait, also on a validated metered network). */
    fun whyWaiting(online: Boolean, unfavourable: Boolean, refused: Boolean): String = when {
        refused -> "the player chose Not now for this title"
        !online -> "no validated network"
        unfavourable -> "mobile data, power saving or a hot phone"
        else -> "waiting for the next session"
    }

    fun whyWaiting(context: Context, app: String): String =
        whyWaiting(AutoComponents.online(context), AutoComponents.unfavourable(context), refused(context, app))

    /** A title that closed is still waiting for DroidDeck-Proton and nothing will fetch it in this session: logged as a warning. */
    fun isFailure(outcome: Outcome, reason: String): Boolean = (reason == FAILED || reason == KNOWN) && outcome == Outcome.WAIT_NETWORK

    /** The player pressed "Install" in the prompt: that is the choice, so it is asked for whatever the network says. */
    fun accept(context: Context) {
        val own = tool()
        ProtonExtras.setDeclined(context, false)
        if (ProtonExtras.installedAll(context, own).isEmpty()) ProtonExtras.enqueue(context, own)
    }
}
