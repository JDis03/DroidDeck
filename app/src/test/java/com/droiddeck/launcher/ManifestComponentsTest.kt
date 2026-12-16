package com.droiddeck.launcher

import java.io.File
import javax.xml.parsers.DocumentBuilderFactory
import org.junit.Assert.assertTrue
import org.junit.Test
import org.w3c.dom.Element

/**
 * Every activity, service, receiver and provider the app's own manifest declares must be a class the app
 * ships. A missing one is not caught by the build: Android only fails when it starts the component, in its
 * own process. Example: the shortcuts receiver (gone with the Home button shortcuts in v0.5.5.1) came back in
 * the manifest with a base merge, and every app update then crashed its ':shortcuts_sync' process with
 * ClassNotFoundException.
 */
class ManifestComponentsTest {
    private fun manifest(): File =
        listOf("src/main/AndroidManifest.xml", "app/src/main/AndroidManifest.xml").map(::File).first { it.isFile }

    @Test
    fun everyDeclaredComponentClassExists() {
        val f = DocumentBuilderFactory.newInstance().apply { isNamespaceAware = true }
        val doc = f.newDocumentBuilder().parse(manifest())
        val ns = "http://schemas.android.com/apk/res/android"
        val names = mutableListOf<String>()
        for (tag in listOf("activity", "service", "receiver", "provider")) {
            val nodes = doc.getElementsByTagName(tag)
            for (i in 0 until nodes.length) {
                val e = nodes.item(i) as Element
                val n = e.getAttributeNS(ns, "name")
                if (n.isNotEmpty()) names += if (n.startsWith(".")) "com.droiddeck.launcher$n" else n
            }
        }
        assertTrue("the manifest lists no components (parse broken?)", names.size >= 10)
        val missing = names.filter { runCatching { Class.forName(it, false, javaClass.classLoader) }.isFailure }
        assertTrue("declared in AndroidManifest.xml but not in the app: $missing (of ${names.size})", missing.isEmpty())
    }
}
