package com.droiddeck.launcher.storage

import org.junit.Assert.assertEquals
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class ProtonLogsCleanTest {
    @Test fun oneTapCleanUpsLeaveProtonLogsToTheirOwnButton() {
        val logs = SystemCacheUsage(SystemCache.PROTON_LOGS, emptyList(), 1500L)
        val temp = SystemCacheUsage(SystemCache.TEMP, emptyList(), 700L)
        val r = StorageReport(0, 0, 0, emptyMap(), 0, 0, 0, 0, emptyList(), emptyList(), emptyList(), emptyList(), 0, emptyList(), emptyList(), 0,
            emptyList(), true, systemCaches = listOf(temp, logs))
        assertEquals(2200L, r.systemCacheBytes)
        assertEquals(700L, r.systemCacheBulkBytes)
        assertEquals(700L, StorageState.bytes(r, CleanItem.SYSTEM_CACHES))
    }
}
