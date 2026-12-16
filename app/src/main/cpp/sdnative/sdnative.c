#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdint.h>
#include <jni.h>
#include <stdatomic.h>
#include <sys/syscall.h>
#include <unistd.h>

JNIEXPORT void JNICALL
Java_com_droiddeck_launcher_input_FakeInputWriter_nativeStoreFence(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    atomic_thread_fence(memory_order_release);
}

JNIEXPORT jint JNICALL
Java_com_droiddeck_launcher_session_ThreadSignals_tgkill(JNIEnv *env, jclass clazz, jint tgid, jint tid, jint signal) {
    (void)env;
    (void)clazz;
    return syscall(SYS_tgkill, tgid, tid, signal) == 0 ? 0 : errno;
}

// Wakes the fake pad report threads (libfakeinput, in the Steam process) blocked on a word of the shared ring file.
// The mapping is MAP_SHARED, so the futex must not be the _PRIVATE variant. bump: add 1 to the word first (the
// writer publishes its state before calling this; a reader that read the word before it read the state then cannot
// miss the change).
JNIEXPORT void JNICALL
Java_com_droiddeck_launcher_input_FakeInputWriter_nativeWake(JNIEnv *env, jclass clazz, jobject buffer, jint offset, jboolean bump) {
    (void)clazz;
    char *base = (*env)->GetDirectBufferAddress(env, buffer);
    if (!base || offset < 0 || (offset & 3)) return;
    _Atomic uint32_t *word = (_Atomic uint32_t *)(base + offset);
    if (bump) atomic_fetch_add_explicit(word, 1, memory_order_release);
    else atomic_thread_fence(memory_order_seq_cst);
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}
