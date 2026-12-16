package com.droiddeck.launcher.core

object LogRedactor {
    internal const val MAX_LINE_LENGTH = 64 * 1024
    internal const val OVERSIZED_LINE = "<oversized log line withheld>"

    private data class MatcherKey(val pattern: String, val options: Set<RegexOption>)

    private class MatcherCache : LinkedHashMap<MatcherKey, java.util.regex.Matcher>(32, 0.75f, true) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<MatcherKey, java.util.regex.Matcher>?): Boolean =
            size > 32
    }

    private val matchers = object : ThreadLocal<MatcherCache>() {
        override fun initialValue(): MatcherCache = MatcherCache()
    }

    private fun <T> withMatcher(
        regex: Regex,
        input: CharSequence,
        action: (java.util.regex.Matcher) -> T,
    ): T {
        val key = MatcherKey(regex.pattern, regex.options)
        val matcher = matchers.get()!!.getOrPut(key) { regex.toPattern().matcher("") }
        return try {
            action(matcher.reset(input))
        } finally {
            matcher.reset("")
        }
    }

    private fun replaceMatches(input: String, regex: Regex, replacement: String): String =
        replaceMatches(input, regex) { replacement }

    private fun replaceMatches(
        input: String,
        regex: Regex,
        replacement: (java.util.regex.Matcher) -> String,
    ): String = withMatcher(regex, input) { matcher ->
        if (!matcher.find()) return@withMatcher input
        val out = StringBuffer(input.length)
        do {
            matcher.appendReplacement(out, java.util.regex.Matcher.quoteReplacement(replacement(matcher)))
        } while (matcher.find())
        matcher.appendTail(out)
        out.toString()
    }

    private fun matchesEntire(input: String, regex: Regex): Boolean =
        withMatcher(regex, input) { it.matches() }

    private fun isHidlLoaderDiagnostic(input: String, match: java.util.regex.Matcher): Boolean {
        if (!matchesEntire(match.group(), HIDL_SHARED_LIBRARY)) return false
        val start = match.start()
        val end = match.end()
        val prefix = "library \""
        val suffix = "\" not found"
        val earliestQuote = (start - 4096).coerceAtLeast(0)
        var quote = start - 1
        while (quote >= earliestQuote && input[quote] != '"') {
            val char = input[quote]
            if (!char.isLetterOrDigit() && char !in "/._-") return false
            quote--
        }
        if (quote < earliestQuote) return false
        val pathStart = quote + 1
        if (pathStart < start && (input[start - 1] != '/' ||
                !(input.regionMatches(pathStart, "/vendor/", 0, 8) ||
                    input.regionMatches(pathStart, "/system/", 0, 8)))) return false
        val prefixStart = quote - prefix.length + 1
        val suffixEnd = end + suffix.length
        return prefixStart >= 0 && suffixEnd <= input.length &&
            input.regionMatches(prefixStart, prefix, 0, prefix.length, ignoreCase = true) &&
            input.regionMatches(end, suffix, 0, suffix.length, ignoreCase = true) &&
            (prefixStart == 0 || !(input[prefixStart - 1].isLetterOrDigit() || input[prefixStart - 1] == '_')) &&
            (suffixEnd == input.length || !(input[suffixEnd].isLetterOrDigit() || input[suffixEnd] == '_'))
    }

    private val EMAIL = Regex("[A-Za-z0-9._%+\\-]+@[A-Za-z0-9.\\-]+\\.[A-Za-z]{2,}")
    // LOG-AUDIT: the bridge names a process or a wait '<exe or call>@<thread>.exe' (255 corpus lines); no mail domain ends so.
    private val NOT_A_MAIL_DOMAIN = Regex("(?i).*\\.(?:exe|dll)$")
    private val HIDL_SHARED_LIBRARY = Regex(
        "(?:android\\.(?:hardware|frameworks|hidl|system)|vendor\\.[A-Za-z0-9_]+\\.hardware)" +
            "(?:\\.[A-Za-z0-9_]+)+@[0-9]+\\.[0-9]+(?:-[A-Za-z0-9_]+)*\\.so"
    )

    private val JWT_LABELLED = Regex("(?i)(\\bJWT[\\s=:]+)(\\d{8,})")
    // A JWT's header starts the text (Steam's: 'eyAi', others 'eyJ'), never in the middle of a word: a MIUI window name
    // 'sendBackKeyEvent-com.droiddeck.launcher.mali' was taken for one (LOG-AUDIT, 118 corpus lines).
    private val JWT_BASE64 = Regex("(?<![A-Za-z0-9_\\-.])ey[A-Za-z0-9_\\-]{6,}\\.[A-Za-z0-9_\\-]{6,}\\.[A-Za-z0-9_\\-]{6,}")
    private val GUID = Regex("\\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\\b")
    private const val GUID_TEXT = "[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}"
    // COM interface/class IDs are public constants that name a type (the same on every PC), so they stay readable
    // where only they can appear (a player log: the interface RE3 asked DXVK's D3D11 device for was scrubbed):
    //  - DXVK's own line for an unknown QueryInterface: its level prefix and the bare ID, nothing else on the line
    //    (com_guid.cpp prints it so, right after 'Unknown interface query');
    //  - a Wine/vkd3d debug line of a COM or graphics channel, braced IDs only ({...} = debugstr_guid).
    // Everything else stays redacted: device/driver UUIDs, boot ids, Steam/cloud file names, volume and device
    // instance IDs (mountmgr, dinput, setupapi, hid... channels), and bare IDs even inside a COM line (paths).
    private val DXVK_IID_LINE = Regex("^\\s*(?:trace|debug|info|warn|err):  \\{?$GUID_TEXT\\}?\\s*$")
    private val WINE_COM_LINE = Regex(
        "^\\s*(?:[0-9]+\\.[0-9]+:)?(?:[0-9A-Fa-f]{4,8}:){0,2}(?:fixme|err|warn|trace):(?:" +
            "combase|ole|oleaut|d3d|d3d8|d3d9|d3d10|d3d11|d3d12|dxgi|d3dcompiler|d3dx|wined3d|ddraw|dxcore|" +
            "mfplat|mf|mfreadwrite|quartz|strmbase|windowscodecs|xaudio2|vkd3d):|" +
            "^\\s*[0-9A-Fa-f]{4}:(?:fixme|err|warn|info|trace):[A-Za-z0-9_]*QueryInterface:"
    )
    private fun redactGuids(text: String): String {
        if (DXVK_IID_LINE.matches(text)) return text
        val comLine = WINE_COM_LINE.containsMatchIn(text)
        return replaceMatches(text, GUID) { m ->
            val braced = m.start() > 0 && text[m.start() - 1] == '{' && m.end() < text.length && text[m.end()] == '}'
            if (comLine && braced) m.group() else "<redacted:guid>"
        }
    }
    private val SECRET_KV = Regex(
        "(?i)(\\b(?:access[_-]?token|refresh[_-]?token|auth[_-]?token|authtoken|token|authcode|auth[_-]?password|" +
            "auth[_-]?ticket|ticket|sessionid|steamloginsecure|webapikey|api[_-]?key|" +
            "machine[_-]?auth(?:[_-]?token)?|machineauth|password|passwd|pwd|secret)[\"']?\\s*[=:]\\s*)" +
            "(?:([\"'])((?:\\\\.|(?!\\2)[^\\\\\\r\\n]){4,})\\2|([^\\s\"'<>&;,]{4,}))"
    )
    private val GUARD_CODE = Regex(
        // a word of its own: '2fa' inside a hex hash (Steam's library cache, the stuck-pipeline list) is no code (LOG-AUDIT)
        "(?i)(?<![A-Za-z0-9])((?:steam\\s*)?guard\\s*code[\\s:=]*|two[\\s-]?factor[\\s:=]*|2fa[\\s:=]*)([A-Za-z0-9]{5})"
    )
    private val WEBAPI_KEY = Regex("\\b[0-9A-Fa-f]{32}\\b")
    // 32-hex ids that name no person (LOG-AUDIT, corpus counts): the Mali driver's build id after its version
    // ('v1.r44p1-01eac0.<id>', the same on every phone with that firmware), an SDL pad-model GUID ('SDL Mapping for 45e/28e: <id>,'
    // = bus, vendor, product, version) and the bridge's pipeline-cache file names ('<vendor>-<device>-<pipelineCacheUUID>-<exe>.vkpc').
    private val KEY_KEPT_BEFORE = Regex("(?:\\bv\\d+\\.r\\d+p\\d+-[0-9A-Za-z]{2,8}\\.|SDL Mapping for [0-9a-fA-F]{1,4}/[0-9a-fA-F]{1,4}: |" +
        "vkbridge-pipelines/(?:probe-)?[0-9a-f]{4}-[0-9a-f]{8}-|" +
        // DXVK's shader names '<stage>.<hash>' (d3d11/dxgi logs): the hash of the game's shader code, which triage needs
        "(?:^|[\\s:,(])(?:vs|hs|ds|gs|ps|fs|cs)\\.)$")
    private val KEY_KEPT_AFTER = Regex("^(?:-[A-Za-z0-9_.+\\-]{1,40}\\.vkpc\\b|,)")
    private fun keptKey(text: String, m: java.util.regex.Matcher): Boolean {
        val before = text.substring(maxOf(0, m.start() - 48), m.start())
        if (!KEY_KEPT_BEFORE.containsMatchIn(before)) return false
        val after = text.substring(m.end(), minOf(text.length, m.end() + 48))
        return before.endsWith(".") || KEY_KEPT_AFTER.containsMatchIn(after)
    }
    private val RESIDUAL = Regex(
        "(?i)\\b(jwt|token|ticket|sessionid|steamloginsecure|machineauth)\\b[\\s=:]*([A-Za-z0-9+/=_\\-]{12,})"
    )
    private val LONG_TOKEN = Regex("[A-Za-z0-9_\\-]{88,}")
    // Diagnostic dumps (FEX MBAV/MBDEC 'bytes@<addr> <hex>', 'stack ... @<sp> <hex>'): a run of hex digits only, right after an '@<hex address>'
    // marker, is code or stack bytes, not a secret (11-29: it ate FEX dumps). A bare or labelled hex blob still goes.
    private val HEX_DUMP_MARKER = Regex("@[0-9A-Fa-f]{4,16}\\s+$")
    private fun isHexDump(text: String, m: java.util.regex.Matcher): Boolean =
        m.group().all(::isHex) && HEX_DUMP_MARKER.containsMatchIn(text.substring(maxOf(0, m.start() - 24), m.start()))
    // DroidDeck's own session ids ('2026-11-29-01-steam', '2026-11-29-03-sh'): a date, a counter and the mode, no secret.
    private val OWN_SESSION_ID = Regex("\\d{4}-\\d{2}-\\d{2}-\\d{2,3}-[a-z]{1,12}")
    private val STEAMID64 = Regex("\\b(76561)(\\d{8})(\\d{4})\\b")
    private val STEAMID3 = Regex("\\[U:1:(\\d+)]")
    // More forms of the same account id (11-30 corpus scan): Steam's userdata/<account id>/ folder in its own logs (nearly every upload),
    // parental_log.txt's 'Account ID: <id>', a hex SteamID64 (0x0110000100000000 + id, UE online-subsystem lines) and SteamID2 STEAM_X:Y:Z.
    private val STEAM_USERDATA = Regex("(?i)(userdata[/\\\\]+)(\\d{3,10})(?=[/\\\\'\"\\s]|$)")
    private val STEAM_ACCOUNT_ID = Regex("(?i)(\\baccount\\s?id\\s*[:=]\\s*)(\\d{3,10})\\b")
    private val STEAMID64_HEX = Regex("(?i)(?<![0-9a-z])((?:0x)?0?1100001)([0-9a-f]{4})([0-9a-f]{4})(?![0-9a-z])")
    private val STEAMID2 = Regex("\\b(STEAM_[0-5]:[01]:)(\\d+)\\b")
    private fun maskDigits(id: String) = if (id.length > 4) "*".repeat(id.length - 4) + id.takeLast(4) else id
    private val EXTERNAL_ADDR = Regex("(?i)(external\\s+(?:ip\\s+)?address\\s*[:=]?\\s*|external\\s+ip\\s*[:=]?\\s*)([0-9A-Fa-f:.]{7,})")
    private val IPV4 = Regex("(?<![0-9.])(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})(?![0-9.])")
    private val IPV6 = Regex("(?<![0-9A-Za-z:])[0-9A-Fa-f]{0,4}(?::[0-9A-Fa-f]{0,4}){2,7}(?:%[A-Za-z0-9_.]+)?(?![0-9A-Za-z:])")
    private val MAC = Regex("(?i)(?<![0-9a-z:-])[0-9a-f]{2}([:-])(?:[0-9a-f]{2}\\1){4}[0-9a-f]{2}(?![0-9a-z:-])")
    private val MAC_FIELD = Regex(
        "(?i)(\\bmac(?:[_ ]?address)?[\"']?\\s*[:=]\\s*[\"']?)[0-9a-f]{2}([:-])" +
            "(?:[0-9a-f]{2}\\2){4}[0-9a-f]{2}(?![0-9a-z:-])"
    )
    private val DEVICE_IDENTIFIER = Regex(
        "(?i)(\\b(?:android[_ ]?id|(?:device|controller)[_ ]?serial|serial(?:[_ ]?number)?|build\\.serial)" +
            "[\"']?\\s*[:=]\\s*)(\"[^\"\\r\\n<>]+\"|'[^'\\r\\n<>]+'|[^\\s\"'<>&;,\\[\\]{}]+)"
    )

    private val LOGIN_STATE = Regex("(?i)(OnLoginStateChange:? )([^\\s<]\\S*)")
    private val LOGIN_USERS = Regex("(OnLoginUsersChanged )(\\S.*)$")

    private const val ACCOUNT_VALUE = "(\"[^\"<\\r\\n]+\"|'[^'<\\r\\n]+'|[^\\s\"'<>&;,}]+)"
    private val ACCOUNT_KV = Regex(
        "(?i)(?<![A-Za-z0-9_])(account[_-]?name|account[_-]?id|user[_-]?name|epicusername)" +
            "([\"']?\\s*[=:]\\s*|[\"']\\s+)" + ACCOUNT_VALUE
    )
    private val LOGIN_KV = Regex(
        "(?i)(?<![A-Za-z0-9_])(login)(\\s*=\\s*|[\"']\\s*[=:]\\s*|[\"']\\s+)" + ACCOUNT_VALUE
    )

    // Steam's LAN / Remote Play / peer-content lines name the other PC (its computer name, often a person's name; T29 S10+ a player log:
    // remote_connections.txt and content_log.txt): "client <id> (<name>)", "peer server '<name>'", "to host <name> (", "Peer - <name> (".
    // DroidDeck (the guest's own name) stays.
    private val HOST_CLIENT = Regex("(?i)(\\bclient\\b[^()\\r\\n]{0,40}?\\d{5,}\\s*\\()([^()\\r\\n]{1,64})(\\))")
    private val HOST_PEER_SERVER = Regex("(?i)(\\bpeer server ')([^'\\r\\n]{1,64})(')")
    private val HOST_TO_HOST = Regex("(?i)(\\binterface to host )(\\S{1,64})( \\()")
    private val HOST_PEER = Regex("(\\bPeer - )([^()\\r\\n]{1,64}?)( \\()")
    private const val OWN_HOST = "DroidDeck"

    private fun hostName(m: java.util.regex.Matcher): String =
        if (m.group(2) == OWN_HOST) m.group() else "${m.group(1)}<redacted:host>${m.group(3)}"

    private class Learned(val regex: Regex, val needs: String?)

    @Volatile
    private var accounts: List<Learned> = emptyList()

    internal const val MAX_LEARN_INPUT_BYTES = 2 * 1024 * 1024
    private const val MAX_LEARNED_ACCOUNTS = 2048
    private const val MAX_LEARNED_ADDRESSES = 1024
    private const val MAX_ACCOUNT_LENGTH = 256

    private fun boundedText(file: java.io.File): String? = try {
        file.inputStream().buffered().use { input ->
            val out = java.io.ByteArrayOutputStream()
            val buffer = ByteArray(16 * 1024)
            var remaining = MAX_LEARN_INPUT_BYTES
            while (remaining > 0) {
                val read = input.read(buffer, 0, minOf(buffer.size, remaining))
                if (read < 0) return out.toString(Charsets.UTF_8.name())
                if (read == 0) continue
                out.write(buffer, 0, read)
                remaining -= read
            }
            if (input.read() != -1) null else out.toString(Charsets.UTF_8.name())
        }
    } catch (_: Exception) {
        null
    }

    fun learnAccounts(vararg loginUsers: java.io.File): Boolean {
        val names = LinkedHashSet<String>()
        val kv = Regex("\"(AccountName|PersonaName)\"\\s+\"([^\"]*)\"")
        var unread = false
        for (file in loginUsers) {
            if (!file.isFile) continue
            val text = boundedText(file)
            if (text == null) {
                unread = true
                continue
            }
            for (match in kv.findAll(text)) {
                val name = match.groupValues[2].trim()
                if (name.length < 3) continue
                if (name.length > MAX_ACCOUNT_LENGTH || names.size >= MAX_LEARNED_ACCOUNTS) {
                    unread = true
                    break
                }
                names += name
            }
        }
        val learned = names.map { name ->
            val needs = name.lowercase().takeIf { name.all { it.code < 0x80 } }
            Learned(Regex("(?i)(?<![A-Za-z0-9_])" + Regex.escape(name) + "(?![A-Za-z0-9_])"), needs)
        }
        accounts = if (unread) (learned + accounts).distinctBy { it.regex.pattern }.take(MAX_LEARNED_ACCOUNTS) else learned
        return !unread
    }

    fun learnFromRuntime(root: java.io.File): Boolean {
        val addressesComplete = learnOwnAddresses(java.io.File(root, "etc/droiddeck-net"))
        val accountsComplete = learnAccounts(
            java.io.File(root, "root/.local/share/Steam/config/loginusers.vdf"),
            java.io.File(root, "root/.droiddeck-x64/.local/share/Steam/config/loginusers.vdf"),
        )
        matchers.remove()
        return addressesComplete && accountsComplete
    }

    @Volatile
    private var own: List<Learned> = emptyList()

    fun learnOwnAddresses(linkFile: java.io.File): Boolean {
        val found = ArrayList<Learned>()
        try {
            val text = if (linkFile.isFile) boundedText(linkFile) ?: return false else ""
            text.lineSequence().forEach { line ->
                val addr = line.trim().takeIf { it.startsWith("addr ") }?.split(Regex("\\s+"))?.getOrNull(1) ?: return@forEach
                if (found.size >= MAX_LEARNED_ADDRESSES) return false
                when (kind(addr)) {
                    "public IPv6" -> {
                        val groups = expand6(addr)?.take(4) ?: return@forEach
                        val prefix = groups.joinToString(":") { g -> "0{0,3}" + Regex.escape(g.trimStart('0').ifEmpty { "0" }) }
                        found += Learned(
                            Regex("(?i)(?<![0-9A-Fa-f:])$prefix(?::[0-9A-Fa-f]{0,4}){1,4}(?:%[A-Za-z0-9_.]+)?"),
                            groups[0].trimStart('0').ifEmpty { "0" },
                        )
                    }
                    "public IPv4" -> found += Learned(Regex("(?<![0-9.])" + Regex.escape(addr) + "(?![0-9.])"), addr)
                }
            }
        } catch (e: Exception) {
            return false
        }
        own = found
        return true
    }

    fun kind(address: String): String? {
        val a = address.substringBefore('%')
        IPV4.matchEntire(a)?.let { m ->
            val o = m.groupValues.drop(1).map { it.toInt() }
            if (o.any { it > 255 }) return null
            return when {
                o[0] == 127 -> "loopback IPv4"
                o[0] == 10 || (o[0] == 172 && o[1] in 16..31) || (o[0] == 192 && o[1] == 168) -> "private IPv4"
                o[0] == 169 && o[1] == 254 -> "link-local IPv4"
                o[0] == 100 && o[1] in 64..127 -> "carrier-NAT IPv4"
                else -> "public IPv4"
            }
        }
        val g = expand6(a) ?: return null
        val first = g[0].toInt(16)
        return when {
            g.all { it.toInt(16) == 0 } || (g.take(7).all { it.toInt(16) == 0 } && g[7].toInt(16) == 1) -> "loopback IPv6"
            first and 0xffc0 == 0xfe80 -> "link-local IPv6"
            first and 0xfe00 == 0xfc00 -> "private IPv6"
            else -> "public IPv6"
        }
    }

    private fun expand6(address: String): List<String>? {
        val a = address.substringBefore('%')
        if (!a.contains(':') || a.count { it == ':' } > 7 || a.contains(":::")) return null
        if (!a.all { it.isDigit() || it in 'a'..'f' || it in 'A'..'F' || it == ':' }) return null
        val parts = if (a.contains("::")) {
            val (head, tail) = a.split("::", limit = 2)
            val h = if (head.isEmpty()) emptyList() else head.split(':')
            val t = if (tail.isEmpty()) emptyList() else tail.split(':')
            if (h.size + t.size > 7) return null
            h + List(8 - h.size - t.size) { "0" } + t
        } else a.split(':')
        if (parts.size != 8 || parts.any { it.isEmpty() || it.length > 4 }) return null
        return parts.map { it.lowercase() }
    }

    fun describeAddresses(text: String): String {
        var out = replaceMatches(text, IPV6) { m -> kind(m.group())?.let { "<$it>" } ?: m.group() }
        out = replaceMatches(out, IPV4) { m -> kind(m.group())?.let { "<$it>" } ?: m.group() }
        return out
    }

    const val IN_MEMORY_SCRUB_MAX = 64L * 1024 * 1024

    fun isBinary(file: java.io.File): Boolean = try {
        file.inputStream().use { input ->
            val buf = ByteArray(4096)
            val n = input.read(buf)
            n > 0 && (0 until n).any { buf[it].toInt() == 0 }
        }
    } catch (e: Exception) {
        true
    }

    fun isText(file: java.io.File): Boolean = file.isFile && file.length() < IN_MEMORY_SCRUB_MAX && !isBinary(file)

    const val RULES_VERSION = 4

    private val LAN_IPV4 = Regex(
        "(?<![\\d.])(?:10\\.\\d{1,3}|192\\.168|172\\.(?:1[6-9]|2\\d|3[01])|169\\.254)\\.\\d{1,3}\\.\\d{1,3}(?!\\.?\\d)"
    )

    fun scrubTo(
        src: java.io.File,
        out: java.io.Writer,
        shouldStop: () -> Boolean = { false },
    ): Boolean = scrubLines(src, out, ::redact, shouldStop)

    // LOG-AUDIT (a player log app.log 'resolver: ... fd06:f832:7b61:0:3e37:12ff:fe5b:9e55'): private (fc00::/7) and link-local IPv6 leave the
    // zip like private IPv4; a public IPv6 whose interface id is EUI-64 (ff:fe in its middle = a network card's MAC) goes too.
    // Other public addresses (DNS servers, Steam's servers) stay.
    private fun lanIpv6(address: String): String? = when (kind(address)) {
        "private IPv6", "link-local IPv6" -> "<lan-address>"
        "public IPv6" -> expand6(address)?.let { g ->
            if (g[5].padStart(4, '0').endsWith("ff") && g[6].padStart(4, '0').startsWith("fe")) "<redacted:ip>" else null
        }
        else -> null
    }

    fun redactForShare(line: String): String {
        if (line.isEmpty()) return line
        if (line.length > MAX_LINE_LENGTH) return OVERSIZED_LINE
        return try {
            val out = SecretScrub.scrub(redact(line), SecretScrub.Urls.KEEP_PATH, "<redacted:token>")
            val lan = replaceMatches(out, LAN_IPV4, "<lan-address>")
            if ("::" in lan || lan.count { it == ':' } >= 7) replaceMatches(lan, IPV6) { m -> lanIpv6(m.group()) ?: m.group() } else lan
        } catch (t: Throwable) {
            "<redaction failed; line withheld>"
        }
    }

    fun scrubForShare(
        src: java.io.File,
        out: java.io.Writer,
        shouldStop: () -> Boolean = { false },
    ): Boolean {
        src.inputStream().buffered().use { input ->
            input.mark(2)
            val first = input.read()
            val second = input.read()
            input.reset()
            if ((first == 0xff && second == 0xfe) || (first == 0xfe && second == 0xff)) {
                out.write("<unsupported encoding; file withheld>\n")
                return true
            }
            val decoder = Charsets.UTF_8.newDecoder()
                .onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT)
            java.io.InputStreamReader(input, decoder).use { reader ->
                val buffer = CharArray(8192)
                val line = StringBuilder(4096)
                var withheld: String? = null
                var afterCr = false
                fun emit() {
                    out.write(withheld ?: redactForShare(line.toString()))
                    out.write("\n")
                    line.setLength(0)
                    withheld = null
                }
                try {
                    while (true) {
                        if (shouldStop()) return false
                        val size = reader.read(buffer)
                        if (size < 0) break
                        if (shouldStop()) return false
                        for (i in 0 until size) {
                            if (shouldStop()) return false
                            val ch = buffer[i]
                            if (afterCr) {
                                afterCr = false
                                if (ch == '\n') continue
                            }
                            if (ch == '\r' || ch == '\n') {
                                emit()
                                afterCr = ch == '\r'
                            } else if (withheld == null) {
                                if (ch == '\u0000' || line.length == MAX_LINE_LENGTH) {
                                    withheld = if (ch == '\u0000') "<unsupported or oversized line withheld>" else OVERSIZED_LINE
                                    line.setLength(0)
                                } else line.append(ch)
                            }
                        }
                    }
                    if (withheld != null || line.isNotEmpty()) emit()
                } catch (_: java.nio.charset.CharacterCodingException) {
                    out.write("<unsupported encoding; file withheld>\n")
                }
            }
        }
        return true
    }


    private fun scrubLines(
        src: java.io.File,
        out: java.io.Writer,
        scrub: (String) -> String,
        shouldStop: () -> Boolean,
    ): Boolean {
        src.bufferedReader().use { input ->
            val chunk = CharArray(8192)
            val line = StringBuilder(4096)
            var oversized = false
            var pendingContent = false
            var pendingCarriageReturn = false

            fun emit() {
                out.write(if (oversized) OVERSIZED_LINE else scrub(line.toString()))
                out.write("\n")
                line.setLength(0)
                oversized = false
                pendingContent = false
            }

            while (true) {
                if (shouldStop()) return false
                val count = input.read(chunk)
                if (count < 0) break
                if (shouldStop()) return false
                for (i in 0 until count) {
                    val char = chunk[i]
                    if (pendingCarriageReturn) {
                        emit()
                        pendingCarriageReturn = false
                        if (char == '\n') continue
                    }
                    when (char) {
                        '\r' -> pendingCarriageReturn = true
                        '\n' -> emit()
                        else -> {
                            pendingContent = true
                            if (!oversized) {
                                if (line.length < MAX_LINE_LENGTH) line.append(char)
                                else {
                                    line.setLength(0)
                                    oversized = true
                                }
                            }
                        }
                    }
                }
            }
            if (pendingCarriageReturn || pendingContent) {
                if (shouldStop()) return false
                emit()
            }
        }
        return true
    }

    private fun quoted(value: String): String {
        val q = value.first().takeIf { it == '"' || it == '\'' }?.toString().orEmpty()
        return "$q<redacted:account>$q"
    }

    private class Line(var text: String) {
        private val unfolded = text.any { it.code >= 0x80 }
        private var lower: String? = null

        fun has(vararg words: String): Boolean {
            if (unfolded) return true
            val folded = lower ?: text.lowercase().also { lower = it }
            return words.any { folded.contains(it) }
        }

        fun set(next: String) {
            if (next != text) {
                text = next
                lower = null
            }
        }

        fun holds(c: Char, times: Int): Boolean {
            var n = 0
            for (ch in text) if (ch == c && ++n >= times) return true
            return false
        }

        inline fun hasRun(length: Int, inRun: (Char) -> Boolean): Boolean {
            var n = 0
            for (ch in text) if (!inRun(ch)) n = 0 else if (++n >= length) return true
            return false
        }
    }

    private fun isHex(c: Char) = c in '0'..'9' || c in 'a'..'f' || c in 'A'..'F'

    // Android's audit log writes a value with a space, quote or other special character as hex (the kernel's
    // audit_log_n_untrustedstring), else quoted: 'path=2F73746F...'. Read back so the other rules scrub the text itself (an account
    // name in a path still goes) instead of LONG_TOKEN taking the whole path for a token (LOG-AUDIT: 274 corpus lines). A value that
    // is not printable text stays as it is.
    private val AUDIT_HEX = Regex("(?<![A-Za-z0-9_])(path|name|comm|exe)=((?:[0-9A-F]{2}){4,512})(?![0-9A-Za-z])")
    private fun auditText(m: java.util.regex.Matcher): String {
        val hex = m.group(2)
        val bytes = ByteArray(hex.length / 2) { i -> hex.substring(2 * i, 2 * i + 2).toInt(16).toByte() }
        val text = runCatching {
            Charsets.UTF_8.newDecoder().onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                .decode(java.nio.ByteBuffer.wrap(bytes)).toString()
        }.getOrNull() ?: return m.group()
        if (text.any { it.code < 0x20 || it == '"' || it.code == 0x7f }) return m.group()
        return "${m.group(1)}=\"$text\""
    }

    fun redact(line: String): String {
        if (line.isEmpty()) return line
        if (line.length > MAX_LINE_LENGTH) return OVERSIZED_LINE
        return try {
            val out = Line(line)
            if ("avc:" in out.text) out.set(replaceMatches(out.text, AUDIT_HEX) { m -> auditText(m) })
            if (out.has("mac")) out.set(replaceMatches(out.text, MAC_FIELD) { "${it.group(1)}<redacted:mac>" })
            if (out.holds(':', 5) || out.holds('-', 5)) out.set(replaceMatches(out.text, MAC, "<redacted:mac>"))
            if (out.has("serial", "android")) out.set(replaceMatches(out.text, DEVICE_IDENTIFIER) {
                val value = it.group(2)
                val quote = value.first().takeIf { char -> char == '\"' || char == '\'' }?.toString().orEmpty()
                "${it.group(1)}${quote}<redacted:serial>${quote}"
            })
            if (out.holds('-', 4)) out.set(redactGuids(out.text))
            if (out.has("jwt")) out.set(replaceMatches(out.text, JWT_LABELLED) { "${it.group(1)}<redacted:jwt>" })
            if ("ey" in out.text) out.set(replaceMatches(out.text, JWT_BASE64, "<redacted:jwt>"))
            if (out.has("token", "auth", "ticket", "sessionid", "steamloginsecure", "api", "machine", "pass", "pwd", "secret")) {
                out.set(replaceMatches(out.text, SECRET_KV) {
                    val quote = it.group(2).orEmpty()
                    val value = it.group(3) ?: it.group(4).orEmpty()
                    if (it.group(1).trimStart().startsWith("sessionid", ignoreCase = true) && OWN_SESSION_ID.matches(value)) it.group()
                    else "${it.group(1)}${quote}<redacted:token>${quote}"
                })

            }
            if (out.has("guard", "factor", "2fa")) out.set(replaceMatches(out.text, GUARD_CODE) { "${it.group(1)}<redacted:code>" })
            if (out.hasRun(32, ::isHex)) out.set(replaceMatches(out.text, WEBAPI_KEY) { m ->
                if (keptKey(out.text, m)) m.group() else "<redacted:key>"
            })
            if ("76561" in out.text) out.set(replaceMatches(out.text, STEAMID64) { "${it.group(1)}********${it.group(3)}" })
            if ("[U:1:" in out.text) out.set(replaceMatches(out.text, STEAMID3) { m ->
                val id = m.group(1)
                "[U:1:${if (id.length > 4) "*".repeat(id.length - 4) + id.takeLast(4) else id}]"
            })
            if (out.has("userdata")) out.set(replaceMatches(out.text, STEAM_USERDATA) { "${it.group(1)}${maskDigits(it.group(2))}" })
            if (out.has("account")) out.set(replaceMatches(out.text, STEAM_ACCOUNT_ID) { "${it.group(1)}${maskDigits(it.group(2))}" })
            if ("1100001" in out.text) out.set(replaceMatches(out.text, STEAMID64_HEX) { "${it.group(1)}****${it.group(3)}" })
            if ("STEAM_" in out.text) out.set(replaceMatches(out.text, STEAMID2) { "${it.group(1)}${maskDigits(it.group(2))}" })
            if (out.has("external")) out.set(replaceMatches(out.text, EXTERNAL_ADDR) { "${it.group(1)}<redacted:ip>" })
            if (out.has("client")) out.set(replaceMatches(out.text, HOST_CLIENT, ::hostName))
            if (out.has("peer")) {
                out.set(replaceMatches(out.text, HOST_PEER_SERVER, ::hostName))
                out.set(replaceMatches(out.text, HOST_PEER, ::hostName))
            }
            if (out.has("host")) out.set(replaceMatches(out.text, HOST_TO_HOST, ::hostName))
            for (r in own) if (r.needs == null || out.has(r.needs)) out.set(replaceMatches(out.text, r.regex, "<redacted:ip>"))
            if (out.has("onloginstatechange")) out.set(replaceMatches(out.text, LOGIN_STATE) { "${it.group(1)}<redacted:account>" })
            if ("OnLoginUsersChanged " in out.text) out.set(replaceMatches(out.text, LOGIN_USERS) { "${it.group(1)}<redacted:account>" })
            if (out.has("account", "user")) {
                out.set(replaceMatches(out.text, ACCOUNT_KV) { "${it.group(1)}${it.group(2)}${quoted(it.group(3))}" })
            }
            if (out.has("login")) out.set(replaceMatches(out.text, LOGIN_KV) { "${it.group(1)}${it.group(2)}${quoted(it.group(3))}" })
            for (r in accounts) if (r.needs == null || out.has(r.needs)) out.set(replaceMatches(out.text, r.regex, "<redacted:account>"))
            if ('@' in out.text) out.set(replaceMatches(out.text, EMAIL) { m ->
                m.group().takeIf { isHidlLoaderDiagnostic(out.text, m) || matchesEntire(m.group(), NOT_A_MAIL_DOMAIN) }
                    ?: "<redacted:email>"

            })
            if (out.has("jwt", "token", "ticket", "sessionid", "steamloginsecure", "machineauth")) {
                out.set(replaceMatches(out.text, RESIDUAL) { "${it.group(1)}=<redacted:token>" })
            }
            if (out.hasRun(88) { it in 'a'..'z' || it in 'A'..'Z' || it in '0'..'9' || it == '_' || it == '-' }) {
                out.set(replaceMatches(out.text, LONG_TOKEN) { m -> m.group().takeIf { isHexDump(out.text, m) } ?: "<redacted:token>" })
            }
            out.text
        } catch (t: Throwable) {
            "<redaction failed; line withheld>"
        }
    }
}
