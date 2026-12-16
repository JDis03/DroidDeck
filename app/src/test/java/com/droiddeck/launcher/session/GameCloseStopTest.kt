package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/** Game close (a G720 tablet, Overwatch 2): the player's Stop asks the game to close itself before the session's hard stop. */
class GameCloseStopTest {
    private fun plan(
        wait: Int = 30, running: Boolean = true, ready: Boolean = true, paused: Boolean = false,
        agent: Boolean = true, steamWithoutGame: Boolean = false,
    ) = GameCloseStop.plan(wait, running, ready, paused, agent, steamWithoutGame)

    @Test fun aRunningGameIsAskedToCloseFirst() {
        assertEquals(GameCloseStop.Plan.ASK_GAME_TO_CLOSE, plan())
    }

    @Test fun theStopIsImmediateWhenTheCloseCannotWork() {
        assertEquals("off", GameCloseStop.Plan.STOP_NOW, plan(wait = 0))
        assertEquals("not running", GameCloseStop.Plan.STOP_NOW, plan(running = false))
        assertEquals("still starting (Cancel on the loading screen)", GameCloseStop.Plan.STOP_NOW, plan(ready = false))
        assertEquals("paused: its processes are stopped", GameCloseStop.Plan.STOP_NOW, plan(paused = true))
        assertEquals("no guest agent", GameCloseStop.Plan.STOP_NOW, plan(agent = false))
        assertEquals("Steam without a game", GameCloseStop.Plan.STOP_NOW, plan(steamWithoutGame = true))
    }

    @Test fun theWaitIsSixtySecondsUnlessDroiddeckEnvSaysOtherwise() {
        // r7b: OW2 took 19-25 s on a G720 tablet; slower phones need more.
        assertEquals(60, GameCloseStop.waitSeconds(null))
        assertEquals(60, GameCloseStop.waitSeconds("DD_OOM_ADJ=0\n"))
        assertEquals(45, GameCloseStop.waitSeconds("DD_GAME_CLOSE_WAIT=10\n DD_GAME_CLOSE_WAIT=45 \n"))
        assertEquals(0, GameCloseStop.waitSeconds("DD_GAME_CLOSE_WAIT=0"))
        assertEquals(120, GameCloseStop.waitSeconds("DD_GAME_CLOSE_WAIT=999"))
        assertEquals(0, GameCloseStop.waitSeconds("DD_GAME_CLOSE_WAIT=-5"))
        assertEquals(60, GameCloseStop.waitSeconds("DD_GAME_CLOSE_WAIT=soon"))
    }

    @Test fun theSwitchWaitsForTheWholeClose() {
        assertEquals(0L, GameCloseStop.switchExtraMs(0))
        assertEquals(65_000L, GameCloseStop.switchExtraMs(60))
    }

    @Test fun theOutcomeNamesWhatHappened() {
        assertEquals("closed", GameCloseStop.outcome(true, "closed", null))
        assertEquals("agent error: bad", GameCloseStop.outcome(false, null, "bad"))
        assertEquals("no answer: TIMEOUT", GameCloseStop.outcome(null, null, "TIMEOUT"))
        assertEquals("no answer", GameCloseStop.outcome(null, null, null))
    }

    /** A fake guest: the agent's answers per call, on a fake clock (a status step without a ping answer takes [statusMs]). */
    private class Fake(
        val asked: GameCloseStop.Asked?,
        val statuses: (Long) -> GameCloseStop.Status?,
        val statusMs: Long = 2_000L,
    ) : GameCloseStop.Guest {
        var now = 0L
        val log = mutableListOf<String>()
        var statusCalls = 0
        override fun ask(waitSeconds: Int, answerMs: Long): GameCloseStop.Asked? {
            assertEquals(GameCloseStop.AGENT_ANSWER_MS, answerMs)
            now += 500
            return asked
        }
        override fun status(asked: GameCloseStop.Asked, answerMs: Long): GameCloseStop.Status? {
            assertEquals(GameCloseStop.AGENT_ANSWER_MS, answerMs)
            statusCalls++
            val answer = statuses(now)
            // the agent waits its 2 s ping only for a running game whose window does not answer at once
            now += when {
                answer == null -> answerMs
                answer.running && answer.pumping == false -> statusMs
                else -> 50L
            }
            return answer
        }
    }

    private fun run(fake: Fake, wait: Int = 60): String =
        GameCloseStop.run(fake, wait, clock = { fake.now }, sleep = { fake.now += it }, log = { fake.log += it })

    private val asked = GameCloseStop.Asked("asked", listOf(4242), listOf(0x600001L))

    @Test fun theStopFollowsAsSoonAsTheGameExits() {
        val fake = Fake(asked, { now -> GameCloseStop.Status(running = now < 19_000, pumping = true) })
        assertEquals("closed", run(fake))
        assertTrue("ended near the exit, not at the wait: ${fake.now}", fake.now in 19_000L..(19_000L + GameCloseStop.STATUS_EVERY_MS + 100))
        assertTrue(fake.log.any { it.contains("closed") })
    }

    @Test fun anAgentThatDoesNotAnswerTheCloseStopsAtOnce() {
        // r7b: a frozen guest (proot tracer stopped) left the app waiting 35 s for the agent; now 5 s.
        val fake = Fake(null, { error("not asked") })
        assertEquals("no answer", run(fake))
        assertEquals(0, fake.statusCalls)
        assertTrue(fake.log.any { it.contains("did not answer") })
    }

    @Test fun anAgentThatStopsAnsweringWhileClosingStopsAtOnce() {
        val fake = Fake(asked, { now -> if (now < 6_000) GameCloseStop.Status(true, true) else null })
        assertEquals("no answer", run(fake))
        assertTrue("stopped within one answer time of the silence: ${fake.now}", fake.now <= 6_000 + GameCloseStop.AGENT_ANSWER_MS + GameCloseStop.STATUS_EVERY_MS)
    }

    @Test fun aGameThatStopsPumpingIsHungAfterTenSeconds() {
        val fake = Fake(asked, { now -> GameCloseStop.Status(running = true, pumping = now < 4_000) })
        assertEquals("hung", run(fake))
        assertTrue("hung after ~10 s of no pump, not the 60 s wait: ${fake.now}",
            fake.now in (3_000L + GameCloseStop.HANG_MS)..(4_000L + GameCloseStop.HANG_MS + 2 * GameCloseStop.STATUS_EVERY_MS))
        assertTrue(fake.log.any { it.contains("hung") })
    }

    @Test fun aGameWithNoWindowLeftKeepsTheWaitWhileItRuns() {
        // It took its window down and is saving: no ping possible, not a hang.
        val fake = Fake(asked, { now -> GameCloseStop.Status(running = now < 30_000, pumping = if (now < 2_000) true else null) })
        assertEquals("closed", run(fake))
    }

    @Test fun aGameThatKeepsRunningEndsAtTheWait() {
        val fake = Fake(asked, { GameCloseStop.Status(running = true, pumping = true) })
        assertEquals("timeout", run(fake))
        assertTrue("${fake.now}", fake.now in 60_000L..(60_000L + GameCloseStop.AGENT_ANSWER_MS + GameCloseStop.STATUS_EVERY_MS))
    }

    @Test fun anAnswerOtherThanAskedStopsAtOnce() {
        for (result in listOf("hung", "no-window", "no-close", "off")) {
            val fake = Fake(GameCloseStop.Asked(result, emptyList(), emptyList()), { error("no wait after $result") })
            assertEquals(result, run(fake))
            assertEquals(0, fake.statusCalls)
        }
    }
}
