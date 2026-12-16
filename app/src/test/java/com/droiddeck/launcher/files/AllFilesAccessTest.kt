package com.droiddeck.launcher.files

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AllFilesAccessTest {
    @Test
    fun androidTenAndOlderNeverAsks() {
        assertFalse(AllFilesAccess.missing(sdk = 29) { false })
    }

    @Test
    fun androidElevenAsksUntilGranted() {
        assertTrue(AllFilesAccess.missing(sdk = 30) { false })
        assertFalse(AllFilesAccess.missing(sdk = 30) { true })
    }

    @Test
    fun newerAndroidAsksUntilGranted() {
        assertTrue(AllFilesAccess.missing(sdk = 35) { false })
        assertFalse(AllFilesAccess.missing(sdk = 35) { true })
    }

    // MaliBridge test87 targets 28: Android keeps such an app on legacy shared storage (READ/WRITE_EXTERNAL_STORAGE),
    // so it must not send players to the all-files Settings page (upstream #2683 asked by the phone's Android version).
    @Test
    fun anAppTargetingAndroidTenOrOlderNeverAsks() {
        assertFalse(AllFilesAccess.missing(sdk = 35, target = 28) { false })
        assertFalse(AllFilesAccess.missing(sdk = 30, target = 29) { false })
        assertTrue(AllFilesAccess.missing(sdk = 35, target = 34) { false })
    }

    @Test
    fun onlySharedStorageNeedsIt() {
        assertTrue(AllFilesAccess.covers("/storage/emulated/0"))
        assertTrue(AllFilesAccess.covers("/storage/1A2B-3C4D/Games"))
        assertTrue(AllFilesAccess.covers("/sdcard/Download"))
        assertFalse(AllFilesAccess.covers("/storage/emulated/0/Android/data"))
        assertFalse(AllFilesAccess.covers("/storage/1A2B-3C4D/Android/obb"))
        assertTrue(AllFilesAccess.covers("/storage/emulated/0/Android"))
        assertTrue(AllFilesAccess.covers("/storage/emulated/0/Android/database"))
        assertTrue(AllFilesAccess.covers("/storage/emulated/0/Download/Android/data"))
        assertTrue(AllFilesAccess.covers("/storage/1A2B-3C4D/Games/Android/obb/x"))
        assertFalse(AllFilesAccess.covers("/storage/emulated/0/Android/data/com.droiddeck.launcher/files"))
        assertFalse(AllFilesAccess.covers("/storage/1A2B-3C4D/Android/obb/com.droiddeck.launcher"))
        assertFalse(AllFilesAccess.covers("/data/user/0/com.droiddeck.launcher/files"))
    }
}
