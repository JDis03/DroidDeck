package com.droiddeck.launcher.stores.epic

import android.util.Log
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder

/**
 * Epic's ownership token, which the Epic Games Launcher hands a game whose catalog sets OwnershipToken (-epicovt=<file>), so that
 * game also starts without the launcher. Public Epic web API: a POST for the signed-in account and the game's
 * "<namespace>:<catalogItemId>", answered with the token's bytes. Protocol as open-source Epic clients (Legendary) describe it;
 * our own code. The token is never logged: only the HTTP status or the error type.
 */
object EpicOwnership {
    private const val TAG = "EpicOwnership"
    private const val HOST = "https://ecommerceintegration-public-service-ecomprod02.ol.epicgames.com"
    private const val USER_AGENT = "EpicGamesLauncher/15.17.1-22692490+++Portal+Release-Live Windows/10.0.19041.1.256.64bit"
    private const val MAX_BYTES = 64 * 1024

    fun prefKey(namespace: String, catalogItemId: String) = "ownership_token_needed:$namespace:$catalogItemId"

    fun attributeSaysNeeded(value: String): Boolean = value.trim().equals("true", ignoreCase = true)

    fun url(accountId: String): String =
        "$HOST/ecommerceintegration/api/public/platforms/EPIC/identities/${URLEncoder.encode(accountId, "UTF-8")}/ownershipToken"

    fun body(namespace: String, catalogItemId: String): String =
        "nsCatalogItemId=" + URLEncoder.encode("$namespace:$catalogItemId", "UTF-8")

    fun fetch(accessToken: String, accountId: String, namespace: String, catalogItemId: String): ByteArray? {
        var conn: HttpURLConnection? = null
        return try {
            conn = (URL(url(accountId)).openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                connectTimeout = 10_000
                readTimeout = 10_000
                doOutput = true
                setRequestProperty("Authorization", "bearer $accessToken")
                setRequestProperty("User-Agent", USER_AGENT)
                setRequestProperty("Content-Type", "application/x-www-form-urlencoded")
            }
            conn.outputStream.use { it.write(body(namespace, catalogItemId).toByteArray()) }
            val status = conn.responseCode
            if (status != 200) {
                Log.w(TAG, "ownership token: HTTP $status")
                return null
            }
            val bytes = conn.inputStream.use { input -> input.readNBytesCompat(MAX_BYTES + 1) }
            if (bytes.isEmpty() || bytes.size > MAX_BYTES) {
                Log.w(TAG, "ownership token: unexpected size ${bytes.size}")
                null
            } else bytes
        } catch (e: Exception) {
            Log.w(TAG, "ownership token: ${e.javaClass.simpleName}")
            null
        } finally {
            conn?.disconnect()
        }
    }

    private fun java.io.InputStream.readNBytesCompat(limit: Int): ByteArray {
        val out = java.io.ByteArrayOutputStream()
        val buf = ByteArray(8192)
        while (out.size() < limit) {
            val n = read(buf, 0, minOf(buf.size, limit - out.size()))
            if (n < 0) break
            out.write(buf, 0, n)
        }
        return out.toByteArray()
    }
}
