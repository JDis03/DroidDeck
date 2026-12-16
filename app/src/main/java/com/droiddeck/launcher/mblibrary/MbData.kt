package com.droiddeck.launcher.mblibrary

import org.json.JSONArray
import org.json.JSONObject

/** One switch for everything the Library tab adds. Off: no rail item, no page, no row on the Games page, no report sheet. */
object MbLibrary {
    const val ENABLED = true
}

class Family(val id: String, val gpuModel: String, val minDriver: Int?, val maxDriver: Int?, val label: String)
class Device(val id: String, val name: String, val gpuModel: String?, val cores: Int?, val driver: String?, val familyId: String?)
class CustomDevice(val name: String, val gpuModel: String?, val familyId: String?, val driver: String?)
/** A result's settings. [launch]: the Steam launch options it used (snapshot key "lo"), when the result carries them. */
class Settings(val res: String?, val mode: String?, val proton: String?, val layer: String?, val inGame: String?, val launch: String? = null)

class Result(
    val deviceId: String, val rating: String?, val fpsMin: Double?, val fpsMax: Double?, val approx: Boolean, val menu: Boolean,
    val evidence: String, val source: String, val date: String, val version: String?, val note: String,
    val custom: CustomDevice?, val settings: Settings?,
    /** A measured run's 1-10 score from the server ("k": gameplay median, one step up when it held steady); null = from rating/fps. */
    val score: Int? = null,
)

class Game(
    val id: String, val appId: Int?, val name: String, val genres: List<String>, val year: Int?,
    val capsule: String?, val hero: String?, val results: List<Result>,
)

class Recent(val appId: Int?, val game: String, val family: String?, val chip: String?, val fpsLo: Double?, val fpsHi: Double?, val version: String?, val day: String, val sendLogs: Boolean)

class Snapshot(
    val version: String, val generated: String, val families: List<Family>, val devices: List<Device>,
    val games: List<Game>, val recent: List<Recent>, val schema: Int = 1,
) {
    val deviceById: Map<String, Device> = devices.associateBy { it.id }
    val gameByAppId: Map<Int, Game> = games.filter { it.appId != null }.associateBy { it.appId!! }

    companion object {
        val EMPTY = Snapshot("", "", emptyList(), emptyList(), emptyList(), emptyList())

        fun parse(text: String): Snapshot {
            val root = JSONObject(text)
            val base = root.optString("base")
            val fam = root.getJSONArray("fam").let { a ->
                List(a.length()) { i ->
                    val f = a.getJSONArray(i)
                    Family(f.getString(0), f.getString(1), f.optIntOrNull(2), f.optIntOrNull(3), f.optString(4))
                }
            }
            val dev = root.getJSONArray("dev").let { a ->
                List(a.length()) { i ->
                    val d = a.getJSONObject(i)
                    Device(d.getString("i"), d.getString("n"), d.optStr("g"), d.optInt("c", 0).takeIf { it > 0 }, d.optStr("r"), d.optStr("f"))
                }
            }
            val games = root.getJSONArray("games").let { a ->
                List(a.length()) { i ->
                    val g = a.getJSONObject(i)
                    Game(
                        g.getString("i"), g.optInt("a", 0).takeIf { it > 0 }, g.getString("n"),
                        g.optJSONArray("g").strings(), g.optInt("y", 0).takeIf { it > 0 },
                        g.optStr("c")?.let { base + it }, g.optStr("h")?.let { base + it },
                        g.optJSONArray("r").objects().map(::result),
                    )
                }
            }
            val recent = root.getJSONArray("recent").let { a ->
                List(a.length()) { i ->
                    val r = a.getJSONObject(i)
                    Recent(r.optInt("a", 0).takeIf { it > 0 }, r.getString("g"), r.optStr("f"), r.optStr("c"), r.optDoubleOrNull("l"), r.optDoubleOrNull("h"), r.optStr("v"), r.getString("d"), r.optInt("s", 0) == 1)
                }
            }
            return Snapshot(root.optString("v"), root.optString("d"), fam, dev, games, recent, root.optInt("schema", 1))
        }

        private fun result(o: JSONObject): Result = Result(
            deviceId = o.getString("d"), rating = o.optStr("r"), fpsMin = o.optDoubleOrNull("l"), fpsMax = o.optDoubleOrNull("h"),
            approx = o.optInt("a", 0) == 1, menu = o.optInt("m", 0) == 1, evidence = o.optString("e"), source = o.optString("s"),
            date = o.optString("t"), version = o.optStr("v"), note = o.optString("n"),
            custom = o.optJSONObject("c")?.let { CustomDevice(it.optString("n"), it.optStr("g"), it.optStr("f"), it.optStr("r")) },
            settings = o.optJSONObject("S")?.let { Settings(it.optStr("res"), it.optStr("mode"), it.optStr("proton"), it.optStr("tl"), it.optStr("ing"), it.optStr("lo")) },
            score = o.optInt("k", 0).takeIf { it in 1..10 },
        )

        private fun JSONObject.optStr(key: String): String? = if (isNull(key)) null else optString(key).ifEmpty { null }
        private fun JSONObject.optDoubleOrNull(key: String): Double? = if (isNull(key)) null else optDouble(key).takeUnless { it.isNaN() }
        private fun JSONArray.optIntOrNull(i: Int): Int? = if (isNull(i)) null else optInt(i)
        private fun JSONArray?.strings(): List<String> = this?.let { a -> List(a.length()) { a.getString(it) } } ?: emptyList()
        private fun JSONArray?.objects(): List<JSONObject> = this?.let { a -> List(a.length()) { a.getJSONObject(it) } } ?: emptyList()
    }
}
