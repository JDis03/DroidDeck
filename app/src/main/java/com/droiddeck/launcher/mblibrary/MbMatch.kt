package com.droiddeck.launcher.mblibrary

/** Library logic ported from the site's query.ts / gpu.ts / device-info.ts: "my device" badges, filtering and sorting. Pure functions. */
enum class Badge { YOURS, SIMILAR, ELSEWHERE, UNTESTED }

class MyDevice(val deviceId: String?, val familyId: String?, val name: String, val gpu: String?, val driver: String?, val cores: Int? = null)

class GameView(
    val game: Game, val badge: Badge, val best: Result?, val own: List<Result>, val similar: List<Result>, val count: Int,
    /** ELSEWHERE only: every result, the GPUs nearest in strength to this device's first (null: the device's GPU strength is unknown). */
    private val nearFirst: List<Result>? = null,
    /** YOURS/SIMILAR whose best row has no score: the closest scored row from the other GPUs (nearest tier), and its device's name. */
    val closest: Result? = null,
    val closestName: String? = null,
    /** With [closest]: the other GPUs' rows nearest first, listed after this device's and its family's. */
    private val othersNearFirst: List<Result> = emptyList(),
) {
    /** What the card lists: own results, or the similar GPU ones, or everything for a game with no results on this GPU. */
    val listed: List<Result> get() = when (badge) {
        Badge.YOURS -> own.sortedWith(MbMatch.byPerformance) + similar.sortedWith(MbMatch.byPerformance) + othersNearFirst
        Badge.SIMILAR -> similar.sortedWith(MbMatch.byPerformance) + othersNearFirst
        Badge.ELSEWHERE -> nearFirst ?: game.results.sortedWith(MbMatch.byPerformance)
        Badge.UNTESTED -> emptyList()
    }
}

enum class Sort(val key: String) { BEST("best"), FPS("fps"), NEW("new"), MOST("most"), AZ("az");
    companion object { fun of(key: String?) = entries.firstOrNull { it.key == key } ?: BEST } }

enum class Filter(val key: String) { RECENT("recent"), ALL("all"), MINE("mine"), WORKS("works"), F60("f60"), UNTESTED("untested"), WANT("favs");
    companion object { fun of(key: String?) = entries.firstOrNull { it.key == key } ?: ALL } }

object MbMatch {
    private val RATINGS = listOf("excellent", "very_playable", "playable", "kinda_playable", "barely_runs", "menu_only", "doesnt_run")
    private val BADGES = listOf(Badge.YOURS, Badge.SIMILAR, Badge.ELSEWHERE, Badge.UNTESTED)
    private val GPU_RE = Regex("""\b(Immortalis|Mali)[- ]?(G\d+(?:[- ]Ultra(?:[- ]NX)?)?)(?:[\s-]*(?:Immortalis[\s-]*)?M[CP](\d+))?""", RegexOption.IGNORE_CASE)
    private val IMMORTALIS_NAME = Regex("""(?i)\bMali-(G\d+)-Immortalis\b""")
    private val OTHER_RE = Regex("""\b(Xclipse|Maleoon)\s*(\d{3})\b|\b(PowerVR)(?:[\s-]+[A-Z]-Series)?[\s-]+([A-Z]{2,4}[\w-]*)""", RegexOption.IGNORE_CASE)
    private val ADRENO_RE = Regex("""\bAdreno\s*(?:\(TM\)\s*)?(\d{3,4})\b""", RegexOption.IGNORE_CASE)

    /** Model codes of the phones the catalog only names by marketing name. */
    internal val SAMSUNG_MODELS = mapOf(
        "SM-X820" to "samsung-galaxy-tab-s10-plus", "SM-X826" to "samsung-galaxy-tab-s10-plus", "SM-X828" to "samsung-galaxy-tab-s10-plus",
        "SM-X930" to "samsung-galaxy-tab-s11-ultra", "SM-X936" to "samsung-galaxy-tab-s11-ultra", "SM-X938" to "samsung-galaxy-tab-s11-ultra",
        "SM-A566" to "samsung-galaxy-a56", "SM-A556" to "samsung-galaxy-a55", "SM-S926" to "samsung-galaxy-s24-plus",
    )

    fun parseGpu(text: String): Pair<String, Int?>? {
        val named = IMMORTALIS_NAME.find(text)
        if (named != null) {
            val cores = Regex("""(?i)M[CP](\d+)""").find(text)?.groupValues?.get(1)?.toIntOrNull()
            return "Immortalis-${named.groupValues[1].uppercase()}" to cores
        }
        GPU_RE.find(text)?.let { m ->
            val brand = if (m.groupValues[1].equals("immortalis", true)) "Immortalis" else "Mali"
            val model = m.groupValues[2].uppercase().replace(Regex("[- ]ULTRA"), "-Ultra").replace(Regex("[- ]NX"), "-NX")
            return "$brand-$model" to m.groupValues[3].toIntOrNull()
        }
        OTHER_RE.find(text)?.let { o ->
            return if (o.groupValues[1].isNotEmpty()) "${o.groupValues[1].lowercase().replaceFirstChar { it.uppercase() }} ${o.groupValues[2]}" to null
            else "PowerVR ${o.groupValues[4].uppercase()}" to null
        }
        ADRENO_RE.find(text)?.let { return "Adreno ${it.groupValues[1]}" to null }
        return null
    }

    fun parseDriver(text: String): String? {
        Regex("""(?:^|[^a-z0-9])(r\d{2}p\d+)(?![0-9])""", RegexOption.IGNORE_CASE).find(text)?.let { return it.groupValues[1].lowercase() }
        Regex("""(?:^|[^a-z0-9])(r\d{2})(?![0-9p])""", RegexOption.IGNORE_CASE).find(text)?.let { return it.groupValues[1].lowercase() }
        return null
    }

    private fun driverMajor(driver: String?): Int? = driver?.let { Regex("""^r(\d+)""", RegexOption.IGNORE_CASE).find(it)?.groupValues?.get(1)?.toIntOrNull() }
    private fun isMali(model: String?): Boolean = model != null && Regex("""^(Mali|Immortalis)-""").containsMatchIn(model)

    fun familyFor(gpuModel: String?, driver: String?, families: List<Family>): String? {
        if (gpuModel == null) return null
        if (!isMali(gpuModel)) return gpuModel.lowercase().replace(Regex("[^a-z0-9]+"), "-")
        val major = driverMajor(driver)
        for (f in families) {
            if (!f.gpuModel.equals(gpuModel, ignoreCase = true)) continue
            if (f.minDriver == null && f.maxDriver == null) return f.id
            if (major == null) return null
            if (f.minDriver != null && major < f.minDriver) continue
            if (f.maxDriver != null && major > f.maxDriver) continue
            return f.id
        }
        return null
    }

    private fun clean(s: String) = s.lowercase().replace(Regex("^(samsung|google|xiaomi)\\s+"), "").replace(Regex("[^a-z0-9+]"), "")

    /** Catalog device by model name (site's matchDevice) or, for Samsung, by the model code. */
    fun matchDevice(model: String?, gpuModel: String?, devices: List<Device>): Device? {
        if (model.isNullOrBlank()) return null
        SAMSUNG_MODELS.entries.firstOrNull { model.uppercase().startsWith(it.key) }?.let { e -> devices.firstOrNull { it.id == e.value } }?.let { return it }
        val m = clean(model)
        if (m.length < 3) return null
        for (d in devices) {
            val base = d.name.replace(Regex("""\s*\(.*?\)"""), "").replace(Regex("""\s+and others$""", RegexOption.IGNORE_CASE), "")
            val parts = base.split(Regex("""\s*/\s*"""))
            val first = parts.first()
            val stem = first.split(" ").dropLast(1).joinToString(" ")
            val names = listOf(first) + parts.drop(1).map { "$stem $it" }
            if (names.any { clean(it) == m } && (gpuModel == null || d.gpuModel == null || d.gpuModel == gpuModel)) return d
        }
        return null
    }

    fun myDevice(model: String?, altNames: List<String>, gpuText: String?, driverText: String?, snap: Snapshot): MyDevice {
        val gpu = gpuText?.let { parseGpu(it) }?.first
        val driver = driverText?.let { parseDriver(it) }
        val device = (listOf(model) + altNames).firstNotNullOfOrNull { matchDevice(it, gpu, snap.devices) }
        val familyId = device?.familyId ?: familyFor(gpu ?: device?.gpuModel, driver ?: device?.driver, snap.families)
        val cores = gpuText?.let { parseGpu(it) }?.second ?: device?.cores
        return MyDevice(device?.id, familyId, device?.name ?: model.orEmpty(), gpu ?: device?.gpuModel, driver ?: device?.driver, cores)
    }

    /**
     * The 1-10 score the tab shows: from the rating (excellent 10, very playable 8, playable 6, kinda playable 4, barely runs 2,
     * menu only 1, doesn't run 1), or for an unrated result from the middle of its in-game fps range (90+ 9, 60+ 8, 45+ 7, 30+ 6,
     * 20+ 4, 10+ 3, else 2). No rating and no in-game fps: no score. A measured run's own score ("k", the steady step
     * included, the site shows the same number) comes first: a steady 27.6 fps run is 5, which no rating word gives.
     */
    fun score(r: Result?): Int? {
        if (r == null) return null
        r.score?.let { return it }
        when (r.rating) {
            "excellent" -> return 10
            "very_playable" -> return 8
            "playable" -> return 6
            "kinda_playable" -> return 4
            "barely_runs" -> return 2
            "menu_only", "doesnt_run" -> return 1
        }
        if (r.fpsMin == null || r.menu) return null
        val f = (r.fpsMin + (r.fpsMax ?: r.fpsMin)) / 2
        return if (f >= 90) 9 else if (f >= 60) 8 else if (f >= 45) 7 else if (f >= 30) 6 else if (f >= 20) 4 else if (f >= 10) 3 else 2
    }

    /** Tone band of a score: 3 = 8-10, 2 = 6-7, 1 = 4-5, 0 = 2-3, -1 = 1. */
    fun scoreBand(score: Int): Int = if (score >= 8) 3 else if (score >= 6) 2 else if (score >= 4) 1 else if (score >= 2) 0 else -1

    fun ratingScore(r: String?): Int {
        if (r == null) return 1
        val i = RATINGS.indexOf(r)
        return when (r) { "doesnt_run" -> 0; "menu_only" -> 2; else -> 8 - i }
    }

    fun evidenceScore(e: String): Int {
        return when (e) { "lab" -> 2; "verified" -> 1; else -> 0 }
    }

    fun fpsMid(r: Result?): Double {
        if (r == null || r.fpsMin == null || r.menu) return 0.0
        return (r.fpsMin + (r.fpsMax ?: r.fpsMin)) / 2
    }

    private fun fpsTier(r: Result): Int? {
        if (r.fpsMin == null || r.menu) return null
        val f = (r.fpsMin + (r.fpsMax ?: r.fpsMin)) / 2
        return if (f >= 60) 5 else if (f >= 45) 4 else if (f >= 30) 3 else if (f >= 20) 2 else 1
    }

    fun performanceScore(r: Result): Int {
        if (r.rating != null) return ratingScore(r.rating)
        val tier = fpsTier(r) ?: return ratingScore(null)
        return ratingScore(RATINGS[5 - tier])
    }

    /** Best first: rating (or the fps step of an unrated row), then fps, then evidence as the tiebreak. */
    val byPerformance: Comparator<Result> = Comparator { a, b -> comparePerformance(a, b) }

    fun comparePerformance(a: Result, b: Result): Int {
        val p = performanceScore(b) - performanceScore(a)
        if (p != 0) return p
        val f = fpsMid(b).compareTo(fpsMid(a))
        if (f != 0) return f
        return evidenceScore(b.evidence) - evidenceScore(a.evidence)
    }

    /** Drops owner tests replaced by a newer owner test of the same game on the same device. */
    fun current(results: List<Result>): List<Result> {
        val newest = HashMap<String, String>()
        for (r in results) if (r.source == "owner_test" && (newest[r.deviceId] ?: "") < r.date) newest[r.deviceId] = r.date
        return results.filter { it.source != "owner_test" || it.date >= (newest[it.deviceId] ?: "") }
    }

    fun bestResult(results: List<Result>): Result? {
        var best: Result? = null
        for (r in current(results)) if (best == null || comparePerformance(r, best) < 0) best = r
        return best
    }

    fun familyOfResult(r: Result, snap: Snapshot): String? = r.custom?.familyId ?: snap.deviceById[r.deviceId]?.familyId

    fun view(game: Game, snap: Snapshot, my: MyDevice?): GameView {
        val results = game.results
        val similar = if (my?.familyId != null) results.filter { it.deviceId != my.deviceId && familyOfResult(it, snap) == my.familyId } else emptyList()
        if (my != null) {
            val own = if (my.deviceId != null) results.filter { it.deviceId == my.deviceId } else emptyList()
            if (own.isNotEmpty()) return withClosest(GameView(game, Badge.YOURS, bestResult(own), own, similar, own.size + similar.size), results, snap, my)
            if (similar.isNotEmpty()) return withClosest(GameView(game, Badge.SIMILAR, bestResult(similar), emptyList(), similar, similar.size), results, snap, my)
        }
        if (results.isNotEmpty()) {
            // No row from this device or its family -> the score comes from the nearest GPU tier, not the strongest
            // chip anywhere. With this device's strength unknown (a GPU the table doesn't know), the best result anywhere, as before.
            val near = nearestFirst(results, snap, my)
            return GameView(game, Badge.ELSEWHERE, near?.let { bestResult(it.first) } ?: bestResult(results), emptyList(), similar, results.size, near?.second)
        }
        return GameView(game, Badge.UNTESTED, null, emptyList(), similar, 0)
    }

    /**
     * 11-16: a family card whose best row has no rating or fps (a verified report without numbers) hid every number release
     * showed for the game. It keeps them: the closest scored row from the other GPUs (nearest tier; the best scored one when this
     * GPU's strength is unknown) goes under it, and those rows are listed after the family's.
     */
    private fun withClosest(v: GameView, results: List<Result>, snap: Snapshot, my: MyDevice): GameView {
        if (v.best == null || score(v.best) != null) return v
        val family = (v.own + v.similar).toSet()
        val others = results.filter { it !in family }
        if (others.isEmpty()) return v
        val ordered = nearestFirst(others, snap, my)?.second ?: others.sortedWith(byPerformance)
        val c = ordered.firstOrNull { score(it) != null } ?: return v
        val name = c.custom?.name ?: snap.deviceById[c.deviceId]?.name ?: c.deviceId
        return GameView(v.game, v.badge, v.best, v.own, v.similar, v.count, null, c, name, ordered)
    }

    /** The results of the device(s) nearest in GPU strength to [my] (log distance), and every result nearest first; null = no strength to compare. */
    internal fun nearestFirst(results: List<Result>, snap: Snapshot, my: MyDevice?): Pair<List<Result>, List<Result>>? {
        val mine = MbGpuClass.strength(my?.gpu, my?.cores) ?: return null
        val dist = results.associateWith { r ->
            val dev = snap.deviceById[r.deviceId]
            val s = MbGpuClass.strength(r.custom?.gpuModel ?: dev?.gpuModel, if (r.custom != null) null else dev?.cores)
            if (s == null) Double.POSITIVE_INFINITY else kotlin.math.abs(kotlin.math.ln(s / mine))
        }
        val min = dist.values.minOrNull() ?: return null
        if (min.isInfinite()) return null
        val nearest = results.filter { dist.getValue(it) - min < 1e-9 }
        val ordered = results.sortedWith(compareBy<Result> { dist.getValue(it) }.then(byPerformance))
        return nearest to ordered
    }

    fun views(snap: Snapshot, my: MyDevice?): List<GameView> {
        return snap.games.map { view(it, snap, my) }
    }

    private fun isMine(v: GameView) = v.badge == Badge.YOURS || v.badge == Badge.SIMILAR

    /** Last played: the app's own last-played time of each installed game, newest first; never played after them, by name. */
    fun recentOrder(views: List<GameView>, lastPlayed: Map<Int, Long>): List<GameView> =
        views.sortedWith(compareByDescending<GameView> { v -> v.game.appId?.let { lastPlayed[it] } ?: 0L }.then(nameOrder))

    fun filter(views: List<GameView>, filter: Filter, query: String, installedAppIds: Set<Int>, want: Set<String>, lastPlayed: Map<Int, Long> = emptyMap()): List<GameView> {
        val words = normalise(query).split(' ').filter { it.isNotEmpty() }
        return views.filter { v ->
            val q = words.isEmpty() || normalise(v.game.name + " " + v.game.genres.joinToString(" ")).let { hay -> words.all { hay.contains(it) } }
            q && when (filter) {
                Filter.ALL -> true
                Filter.RECENT -> v.game.appId != null && v.game.appId in installedAppIds
                Filter.MINE -> v.game.appId != null && v.game.appId in installedAppIds
                Filter.WORKS -> isMine(v) && v.best?.rating != "doesnt_run"
                Filter.F60 -> isMine(v) && fpsMid(v.best) >= 60
                Filter.UNTESTED -> v.badge == Badge.ELSEWHERE || v.badge == Badge.UNTESTED
                Filter.WANT -> v.game.id in want
            }
        }
    }

    private val nameOrder: Comparator<GameView> = Comparator { a, b -> a.game.name.compareTo(b.game.name, ignoreCase = true) }

    fun sort(views: List<GameView>, sort: Sort): List<GameView> {
        val comparator: Comparator<GameView> = when (sort) {
            Sort.BEST -> compareBy<GameView> { BADGES.indexOf(it.badge) }
                .thenByDescending { score(it.best) ?: 0 }
                .thenByDescending { fpsMid(it.best) }
                .then(nameOrder)
            Sort.FPS -> compareByDescending<GameView> { if (isMine(it)) fpsMid(it.best) else -1.0 }.then(nameOrder)
            Sort.NEW -> compareByDescending<GameView> { v -> v.game.results.maxOfOrNull { it.date } ?: "" }.then(nameOrder)
            Sort.MOST -> compareByDescending<GameView> { it.game.results.size }.then(nameOrder)
            Sort.AZ -> nameOrder
        }
        return views.sortedWith(comparator)
    }

    /** The catalog id of a game by its name, the way the site matches names (normalise both). */
    fun catalogIdFor(name: String, snap: Snapshot): String? {
        val n = normalise(name).ifEmpty { return null }
        return snap.games.firstOrNull { normalise(it.name) == n }?.id
    }

    fun normalise(s: String): String = java.text.Normalizer.normalize(s.lowercase(), java.text.Normalizer.Form.NFKD)
        .replace(Regex("[̀-ͯ]"), "").replace(Regex("[^a-z0-9一-鿿]+"), " ").trim()
}

/** The list page's filters: Last played and All as pills, the rest in one menu next to the sync chip. */
object MbFilters {
    val PILLS: List<Filter> = listOf(Filter.RECENT, Filter.ALL)
    val MENU: List<Filter> = listOf(Filter.MINE, Filter.WORKS, Filter.F60, Filter.UNTESTED, Filter.WANT)
    /** The order a controller's shoulder buttons step through. */
    val ALL_IN_ORDER: List<Filter> = PILLS + MENU
    fun inMenu(f: Filter) = f in MENU
    /** Every fresh open of the tab lands on Last played (not the last saved filter). */
    val START: Filter = Filter.RECENT
    /** [START], or All when no installed game is in the list (Last played would be an empty page). */
    fun start(views: List<GameView>, installedAppIds: Set<Int>): Filter =
        if (views.any { v -> v.game.appId?.let { it in installedAppIds } == true }) START else Filter.ALL
}

/**
 * The one sync control: the status line as a small chip; a tap checks now. Not while a game runs or a check is already running.
 * [warn]: the "Couldn't update" look.
 */
class MbSyncChip(val shows: Shows, val tappable: Boolean, val warn: Boolean) {
    enum class Shows { NOTHING, CHECKING, STATUS }
    companion object {
        fun of(checking: Boolean, kind: MbStatusKind?, sessionRunning: Boolean): MbSyncChip = when {
            checking -> MbSyncChip(Shows.CHECKING, false, false)
            kind == null -> MbSyncChip(Shows.NOTHING, false, false)
            else -> MbSyncChip(Shows.STATUS, !sessionRunning, kind == MbStatusKind.FAILED)
        }
    }
}

/**
 * How strong a Mali/Immortalis GPU is, for the tab's nearest-tier fallback: a per-core weight times the cores (the model's usual
 * count when the cores are unknown). The weights are rough relative per-core throughput, newer and Valhall above older and Bifrost;
 * only their order and rough spacing matter, since "nearest" is a log distance. Xclipse, PowerVR and Maleoon: whole-chip values on
 * the same scale. A GPU in neither table: unknown (null), and the tab keeps the best result anywhere for it.
 */
object MbGpuClass {
    private val PER_CORE = mapOf(
        "G31" to 0.5, "G51" to 0.7, "G52" to 1.0, "G71" to 0.9, "G72" to 1.0, "G76" to 1.4,
        "G57" to 1.6, "G68" to 1.6, "G77" to 1.9, "G78" to 2.0, "G310" to 1.0, "G510" to 2.2, "G610" to 2.6, "G710" to 2.8,
        "G615" to 2.9, "G715" to 3.1, "G620" to 3.4, "G720" to 3.6, "G625" to 3.6, "G725" to 4.0, "G925" to 4.4, "G1-Ultra" to 5.0,
        "G2-Ultra" to 5.5,
    )
    private val USUAL_CORES = mapOf(
        "G31" to 2, "G51" to 4, "G52" to 2, "G71" to 8, "G72" to 12, "G76" to 10, "G57" to 3, "G68" to 4, "G77" to 9, "G78" to 14,
        "G310" to 2, "G510" to 4, "G610" to 6, "G710" to 10, "G615" to 6, "G715" to 7, "G620" to 5, "G720" to 12, "G625" to 4,
        "G725" to 10, "G925" to 12, "G1-Ultra" to 12, "G2-Ultra" to 16,
    )
    /** Other makers' GPUs, whole-chip on the same scale (rough; a Pixel 10's PowerVR sits between a G715 MC7 and a G720 MC12). */
    private val WHOLE = mapOf(
        "xclipse 530" to 6.0, "xclipse 540" to 9.0, "xclipse 920" to 30.0, "xclipse 940" to 36.0, "xclipse 950" to 40.0,
        "powervr dxt-48-1536" to 25.0, "maleoon 910" to 15.0, "maleoon 920" to 22.0,
    )
    private val MALI = Regex("""^(Mali|Immortalis)-(G\d+(?:-Ultra)?)""", RegexOption.IGNORE_CASE)

    fun strength(model: String?, cores: Int?): Double? {
        if (model == null) return null
        val m = MALI.find(model) ?: return WHOLE[model.trim().lowercase()]
        val key = m.groupValues[2].uppercase().replace("-ULTRA", "-Ultra")
        val w = PER_CORE[key] ?: return null
        val c = cores ?: USUAL_CORES[key] ?: return null
        return w * c
    }
}
