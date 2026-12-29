// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include "Protocol.h"
#include "checkpoint.h"
#include "interactive.h"
#include "services.inc"

void *kotux_ram;
unsigned long kotux_ram_bytes(void) { return 2 * MACHINE_PAGE; }
static int delivered;
void kotux_service_notify(void) { ++delivered; }

static void period(unsigned op, unsigned stream) {
    char buffer[KOTUX_AUDIO_MIN_BYTES] = {0};
    struct kotux_service_token key;
    unsigned n = sizeof buffer, bytes;
    struct kotux_service message;
    unsigned size = op == KOTUX_AUDIO_PLAY ? n : 0;
    unsigned capacity = op == KOTUX_AUDIO_RECORD ? n : 0;
    assert(kotux_service_submit(KOTUX_AUDIO, op, stream, buffer, size, capacity, &key) == 1);
    assert(!service_take(&message, &bytes));
    assert(bytes == 48 + size && message.resource == stream && message.op == op);
    assert(service_reply(key, buffer, capacity + 1, 0) == EMSGSIZE);
    assert(!service_reply(key, buffer, capacity, 0));
    assert(service_reply(key, NULL, 0, 1) == ESTALE);
    assert(kotux_service_collect(key, buffer, &n, 0) == 1 && n == capacity);
}

int main(void) {
    struct kotux_service_token key;
    struct kotux_service message;
    unsigned bytes;
    assert(service_take(&message, &bytes) == ENOTSUP);
    assert(enable_services(16) == EINVAL);
    assert(!enable_services(KOTUX_AUDIO | KOTUX_MEDIA));
    assert(kotux_service_submit(KOTUX_MEDIA, 1, 0, NULL, 0, KOTUX_SERVICE_BYTES+1, &key) == -1);
    period(KOTUX_AUDIO_RECORD, 1);
    assert(!machine_audio_duplex(0));
    period(KOTUX_AUDIO_PLAY, 2);
    assert(machine_audio_duplex(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)));
    period(KOTUX_AUDIO_STOP, 3);
    assert(machine_audio_duplex(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)));
    period(KOTUX_AUDIO_STOP, 1);
    assert(!machine_audio_duplex(0));
    assert(delivered == 4);
    unsigned char input[3840] = {0};
    for (int i = 0; i < 6; ++i)
        assert(kotux_service_submit(KOTUX_MEDIA, 2, 1, input, sizeof input, 1312, &key) == 1);
    assert(!kotux_service_submit(KOTUX_MEDIA, 2, 1, input, sizeof input, 1312, &key));
    assert(!service_take(&message, &bytes) && message.size == sizeof input);
    key = (struct kotux_service_token){message.epoch, message.id};
    assert(!service_reset());
    assert(service_reply(key, NULL, 0, 0) == ESTALE);
    assert(service_take(&message, &bytes) == EAGAIN);
    assert(service_gpu_read(key, 0, NULL, 0) == ESTALE);
    assert(desktop_save_deferred(1500000000, 0, 0, 1400000000));
    assert(!desktop_save_deferred(2050000000, 0, 0, 1400000000));
    assert(!desktop_save_deferred(3000000000, 0, 0, 2900000000));
    struct kotux_interaction hints = {0};
    assert(!interaction_enabled(&hints));
    hints.policy = UINT32_MAX;
    assert(!interaction_enabled(&hints));
    hints.policy = KOTUX_FEEDBACK;
    assert(interaction_enabled(&hints));
    hints.typing = 1200000000;
    assert(!interaction_delay(&hints, 1300000000, 0, 0));
    assert(interaction_delay(&hints, 1399999999, 1000000000, 1000000000) == KOTUX_TYPING);
    assert(!interaction_delay(&hints, 1400000000, 1000000000, 1000000000));
    hints.navigation = 1300000000;
    assert(interaction_delay(&hints, 1949999999, 1000000000, 1000000000) == KOTUX_NAVIGATION);
    assert(!interaction_delay(&hints, 1950000000, 1000000000, 1000000000));
    hints.response = 1300000000;
    assert(interaction_delay(&hints, 3099999999, 1000000000, 1000000000) == KOTUX_RESPONSE);
    assert(!interaction_delay(&hints, 3100000000, 1000000000, 1000000000));
    hints.typing = hints.response = hints.navigation = 3999999999;
    assert(!interaction_delay(&hints, 4000000000, 1000000000, 1000000000));
    assert(!interaction_delay(&hints, 4000000000, 3999999999, 3999999999));
    hints.policy = KOTUX_CLASSIFIED;
    assert(interaction_delay(&hints, 3999999998, 1000000000, 1000000000) == KOTUX_NAVIGATION);
    hints.tracing = 1;
    for (unsigned i = 0; i < KOTUX_TRACE_COUNT + 1; i++)
        kotux_record(&hints, i, 1, KOTUX_CAPTURE, 0);
    assert(hints.dropped == 1 && hints.head == KOTUX_TRACE_COUNT);
    // Poll every 100 ms, as Linux does.
    const uint64_t tick = 100000000, second = 1000000000, idle = 5 * second;
    struct burst burst = {.work = 1000, .cut = true};
    uint64_t work = 1000;
    assert(!burst_save_deferred(&burst, second + tick, second, work, false));
    // A command after idle runs for 300 ms. Save once it has finished.
    for (int i = 0; i < 3; ++i)
        assert(burst_save_deferred(&burst, idle + i * tick, second, work += BURST_WORK, true));
    assert(!burst_save_deferred(&burst, idle + 3 * tick, second, work + BURST_WORK - 1, true));
    // Work that goes on delays the save by a second and no more.
    burst = (struct burst){.work = work};
    for (int i = 0; i < 10; ++i)
        assert(burst_save_deferred(&burst, idle + i * tick, second, work += BURST_WORK, true));
    assert(!burst_save_deferred(&burst, idle + second, second, work += BURST_WORK, true));
    // Under steady load the next save is due one second after the last cut,
    // even if that save kept the first poll waiting.
    burst = (struct burst){.work = work, .cut = true};
    assert(burst_save_deferred(&burst, idle + 7 * tick, idle, work += BURST_WORK, true));
    assert(!burst_save_deferred(&burst, idle + second, idle, work += BURST_WORK, true));
    // Input without work does not defer a save.
    burst = (struct burst){.work = work};
    assert(!burst_save_deferred(&burst, idle, second, work, true));
    // A rest writes 5 MB/s on average, and takes between 3 and 10 seconds.
    const uint64_t mb = 1000000;
    assert(save_rest(0) == 3 * second && save_rest(15 * mb) == 3 * second && save_rest(30 * mb) == 6 * second);
    assert(save_rest(50 * mb) == 10 * second && save_rest(UINT64_MAX) == 10 * second);
    // Only a busy guest rests.
    const uint64_t end = idle + 10 * second;
    assert(save_resting(idle, end, idle) && save_resting(end - 1, end, end - second) && !save_resting(end, end, end));
    assert(save_resting(idle + 2 * second - 1, end, idle) && !save_resting(idle + 2 * second, end, idle));
    // Polls keep the time of the last work, not of housekeeping.
    burst = (struct burst){.work = work};
    burst_save_deferred(&burst, idle, second, work += BURST_WORK, true);
    burst_save_deferred(&burst, idle + tick, second, work += BURST_WORK - 1, true);
    assert(burst.moved == idle);
    // A save that is first due 5 seconds after its cut still avoids input, for
    // up to 2 seconds. Input from before the cut doesn't count.
    const uint64_t due = 10 * second, from = due - second, before = 5 * second;
    assert(desktop_save_deferred(due, before, from, due - tick));
    assert(desktop_save_deferred(due + 2 * second - 1, before, from, due + 2 * second - tick));
    assert(!desktop_save_deferred(due + 2 * second, before, from, due + 2 * second - tick));
    assert(!desktop_save_deferred(due, due - tick, due - tick, due - 2 * tick));
    hints = (struct kotux_interaction){.policy = KOTUX_CLASSIFIED, .navigation = due - tick};
    assert(interaction_delay(&hints, due, before, from) == KOTUX_NAVIGATION);
    assert(!interaction_delay(&hints, due, before, before) && !interaction_delay(&hints, due, 0, from));
    const uint64_t cut = 1234567890, limit = cut + 30000000000ULL;
    // A stop may take a second, and longer the older the last cut is. After two
    // minutes no estimate can hold up a save.
    assert(!slow_save_deferred(cut, cut, second));
    assert(slow_save_deferred(cut, cut, second + 1));
    assert(slow_save_deferred(cut + 60 * second - 1, cut, 4 * second));
    assert(!slow_save_deferred(cut + 60 * second, cut, 4 * second));
    assert(slow_save_deferred(cut + 120 * second - 1, cut, UINT64_MAX));
    assert(!slow_save_deferred(cut + 120 * second, cut, UINT64_MAX));
    assert(duplex_save_deferred(limit - 1, cut, true));
    assert(!duplex_save_deferred(limit, cut, true));
    assert(!duplex_save_deferred(limit + 1, cut, true));
    assert(!duplex_save_deferred(cut + 1, cut, false));
    assert(!enable_services(0));
}
