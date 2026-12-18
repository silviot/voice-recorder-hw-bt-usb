/* Host-only playback traces. SPDX-License-Identifier: MIT */
#ifndef OPENFW_TEST_PLAYBACK_TRACE_H
#define OPENFW_TEST_PLAYBACK_TRACE_H

#include "hp_tx.h"
#include <stdio.h>
#include <stdlib.h>

/* Hash integer fields in a fixed order, independent of host byte order,
 * structure padding and compiler. Set OPENFW_TRACE_PLAYBACK to print the
 * individual ticks for a before/after diff. Keep the timing assertions too.
 * The reference is the Dec 18 scheduler immediately before its extraction. */
#define PLAYBACK_TRACE_INIT UINT64_C(14695981039346656037)
static uint64_t playback_trace_tick(uint64_t hash, uint32_t ms, const hp_tx_t *tx,
                                    uint32_t txq, uint32_t downstream,
                                    uint32_t dac_queued, uint32_t dac_played)
{
    uint32_t fields[] = {
        ms, tx ? tx->st.pkts : 0u, tx ? tx->ts : 0u,
        tx ? hp_sink_queued(tx->sink) : 0u, txq, downstream,
        tx ? tx->st.pad_pcm : 0u, tx ? tx->bp_state : 0u, tx ? tx->clip_pkts : 0u,
        tx ? hp_tx_packet_bitpool(tx) : 0u, dac_queued, dac_played,
    };
    int dump = getenv("OPENFW_TRACE_PLAYBACK") != NULL;
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        hash = (hash ^ fields[i]) * UINT64_C(1099511628211);
        if (dump) printf("%s%u", i ? "," : "TRACE ", fields[i]);
    }
    if (dump) putchar('\n');
    return hash;
}

#endif
