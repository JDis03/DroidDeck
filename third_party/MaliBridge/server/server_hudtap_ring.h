/* The HUD tap's ring slot for the next copy (server_hudtap.c; pure, host-tested by tests/hudtap_ring_unit.c). The compositor holds up to
 * 4 taps (frame generation: the real 1-2 frames behind the newest tap + the last paired one kept for the generated frames), so the
 * ring has one slot more and the next copy goes to the
 * first slot from 'next' on that the compositor does not hold and whose last copy is done: a held slot never stops the tap while another
 * is free (a strict round robin skipped a copy whenever the next slot was held). -1 = every slot busy. */
#ifndef SERVER_HUDTAP_RING_H
#define SERVER_HUDTAP_RING_H
#include <stdint.h>
#define HT_RING 5u
static inline int ht_ring_pick(uint32_t next, const int in_use[HT_RING], const int copying[HT_RING])
{
    for (uint32_t k = 0; k < HT_RING; k++) {
        const uint32_t i = (next + k) % HT_RING;
        if (!in_use[i] && !copying[i]) return (int)i;
    }
    return -1;
}
#endif
