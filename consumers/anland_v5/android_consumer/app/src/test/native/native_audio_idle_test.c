// Exercise the production workers, socket protocol and deadlines on a Linux host.
#define _GNU_SOURCE
#include <assert.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>

static atomic_int polls, sleeping;

static int observed_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    ++polls;
    if (timeout < 0)
        ++sleeping;
    int result = poll(fds, count, timeout);
    if (timeout < 0)
        --sleeping;
    return result;
}

#define poll observed_poll
#include "../../main/jni/native_audio.c"
#undef poll

struct display_ctx { int fd; };
int dup_display_audio_fd(display_ctx *ctx) { return dup(ctx->fd); }

/* The device stub provides a 48 kHz stream in each direction. Only the real
 * worker threads handle socket traffic or change stream state. */
struct AAudioStreamBuilderStruct { int direction; };
struct AAudioStreamStruct { atomic_int state; };
static AAudioStream output, input;
static atomic_int output_opens, input_attempts;
static atomic_bool fail_next_input;

const char *AAudio_convertResultToText(aaudio_result_t v) { (void)v; return "test"; }
const char *AAudio_convertStreamStateToText(aaudio_stream_state_t v) { (void)v; return "test"; }

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder)
{
    *builder = calloc(1, sizeof(**builder));
    assert(*builder);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *builder)
{
    free(builder);
    return AAUDIO_OK;
}

#define IGNORE_SETTING(name, type) \
    void AAudioStreamBuilder_set##name(AAudioStreamBuilder *b, type v) { (void)b; (void)v; }
IGNORE_SETTING(SampleRate, int32_t)
IGNORE_SETTING(ChannelCount, int32_t)
IGNORE_SETTING(Format, aaudio_format_t)
IGNORE_SETTING(SharingMode, aaudio_sharing_mode_t)
IGNORE_SETTING(Usage, aaudio_usage_t)
IGNORE_SETTING(ContentType, aaudio_content_type_t)
IGNORE_SETTING(PerformanceMode, aaudio_performance_mode_t)
IGNORE_SETTING(InputPreset, aaudio_input_preset_t)

void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *b, aaudio_direction_t dir)
{
    b->direction = dir;
}

void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, AAudioStream_dataCallback cb,
                                         void *data)
{
    assert(b->direction == AAUDIO_DIRECTION_OUTPUT && cb == play_data_cb && data);
}

void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, AAudioStream_errorCallback cb,
                                          void *data)
{
    assert(b->direction == AAUDIO_DIRECTION_OUTPUT && cb == play_error_cb && data);
}

aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **stream)
{
    if (b->direction == AAUDIO_DIRECTION_OUTPUT) {
        ++output_opens;
        *stream = &output;
    } else {
        ++input_attempts;
        if (atomic_exchange(&fail_next_input, false))
            return AAUDIO_ERROR_UNAVAILABLE;
        *stream = &input;
    }
    (*stream)->state = AAUDIO_STREAM_STATE_OPEN;
    return AAUDIO_OK;
}

int32_t AAudioStream_getSampleRate(AAudioStream *s) { (void)s; return 48000; }
int32_t AAudioStream_getChannelCount(AAudioStream *s) { return s == &input ? 1 : 2; }
aaudio_format_t AAudioStream_getFormat(AAudioStream *s) { (void)s; return AAUDIO_FORMAT_PCM_I16; }
aaudio_stream_state_t AAudioStream_getState(AAudioStream *s) { return s->state; }

aaudio_result_t AAudioStream_requestStart(AAudioStream *s)
{
    s->state = AAUDIO_STREAM_STATE_STARTED;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStop(AAudioStream *s)
{
    s->state = AAUDIO_STREAM_STATE_STOPPED;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_close(AAudioStream *s)
{
    s->state = AAUDIO_STREAM_STATE_CLOSED;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_read(AAudioStream *s, void *data, int32_t frames, int64_t timeout)
{
    assert(s == &input && frames == 480 && timeout > 0);
    usleep(10000);
    memset(data, 0, frames * sizeof(int16_t));
    return frames;
}

#define WAIT_FOR(condition) do { \
    uint64_t deadline = now_ms() + 3000; \
    while (!(condition) && now_ms() < deadline) usleep(1000); \
    assert(condition); \
} while (0)

static void check_idle(audio_bridge *b)
{
    /* A worker may still be inside its previous poll with a pending wake.
     * Wait for both notifications to be consumed before counting calls. */
    struct pollfd wakes[] = {
        { .fd = b->play_wake, .events = POLLIN },
        { .fd = b->cap_wake, .events = POLLIN },
    };
    WAIT_FOR(sleeping == 2 && poll(wakes, 2, 0) == 0 && sleeping == 2);
    int before = polls;
    usleep(240000);  // longer than both old 20 ms and 100 ms intervals
    assert(sleeping == 2 && before == polls);
}

static int attach(audio_bridge *b)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) == 0);
    display_ctx ctx = { .fd = fds[0] };
    audio_set_ctx(b, &ctx);
    close(fds[0]);
    return fds[1];
}

static void expect_format(int peer, unsigned role, unsigned quantum)
{
    struct { struct audio_msg header; struct audio_format format; } packet;
    assert(recv(peer, &packet, sizeof(packet), MSG_TRUNC) == sizeof(packet));
    assert(packet.header.type == AUDIO_MSG_FORMAT && packet.header.size == sizeof(packet.format));
    assert(packet.format.role == role && packet.format.rate == 48000);
    assert(packet.format.channels == (role == AUDIO_ROLE_PLAYBACK ? 2u : 1u));
    assert(packet.format.quantum == quantum);
}

static size_t queued(audio_bridge *b)
{
    pthread_mutex_lock(&b->play_lock);
    size_t bytes = b->play_ring_fill;
    pthread_mutex_unlock(&b->play_lock);
    return bytes;
}

int main(void)
{
    alarm(15); // bound lost-wakeup or join regressions
    audio_bridge *b = audio_create();
    assert(b && !b->mic_enabled && !b->keepalive_enabled);
    audio_start(b);
    check_idle(b);
    assert(output.state == AAUDIO_STREAM_STATE_STOPPED && input_attempts == 0);
    assert(polls == 3); // mic parks, playback waits once for idle-stop then parks
    puts("ok  disconnected workers have one initial playback deadline");

    int peer = attach(b);
    expect_format(peer, AUDIO_ROLE_PLAYBACK, 0);
    check_idle(b);
    audio_set_latency(b, 8, 12);
    expect_format(peer, AUDIO_ROLE_PLAYBACK, 384);
    assert(output.state == AAUDIO_STREAM_STATE_STOPPED);
    audio_set_keepalive(b, 1);
    WAIT_FOR(output.state == AAUDIO_STREAM_STATE_STARTED);
    check_idle(b);
    audio_set_keepalive(b, 0);
    WAIT_FOR(output.state == AAUDIO_STREAM_STATE_STOPPED);
    play_error_cb(&output, b, AAUDIO_ERROR_DISCONNECTED);
    expect_format(peer, AUDIO_ROLE_PLAYBACK, 384);
    check_idle(b);
    assert(output_opens == 2);
    puts("ok  silent session parks and wakes for settings and route errors");

    struct { struct audio_msg header; int16_t pcm[2]; } sound = {
        .header = { .type = AUDIO_MSG_PCM, .size = sizeof(sound.pcm) }, .pcm = { 16000, -16000 }
    };
    uint64_t sent = now_ms();
    assert(send(peer, &sound, sizeof(sound), 0) == sizeof(sound));
    WAIT_FOR(queued(b) == sizeof(sound.pcm));
    assert(output.state == AAUDIO_STREAM_STATE_STARTED);
    int16_t pcm[2];
    play_data_cb(&output, b, pcm, 1);
    assert(pcm[0] > 1 && pcm[1] < -1 && !queued(b));
    WAIT_FOR(output.state == AAUDIO_STREAM_STATE_STOPPED);
    assert(now_ms() - sent >= PLAY_IDLE_STOP_MS);
    check_idle(b);
    puts("ok  first PCM packet restarts playback, reaches callback and renews idle deadline");

    fail_next_input = true;
    uint64_t enabled = now_ms();
    audio_set_mic_enabled(b, 1);
    expect_format(peer, AUDIO_ROLE_CAPTURE, 576);
    assert(input_attempts == 2 && now_ms() - enabled >= MIC_RETRY_MS);
    struct audio_msg header;
    assert(recv(peer, &header, sizeof(header), 0) == sizeof(header));
    assert(header.type == AUDIO_MSG_PCM && header.size == 480 * sizeof(int16_t));
    audio_set_mic_enabled(b, 0);
    WAIT_FOR(input.state == AAUDIO_STREAM_STATE_CLOSED);
    check_idle(b);
    puts("ok  mic retries, sends format before PCM and sleeps when disabled");

    audio_set_mic_enabled(b, 1);
    WAIT_FOR(input.state == AAUDIO_STREAM_STATE_STARTED);
    close(peer);
    WAIT_FOR(input.state == AAUDIO_STREAM_STATE_CLOSED);
    check_idle(b);
    audio_set_mic_enabled(b, 0);
    peer = attach(b);
    expect_format(peer, AUDIO_ROLE_PLAYBACK, 384);
    audio_set_ctx(b, NULL);
    assert(recv(peer, &header, sizeof(header), 0) == 0);
    close(peer);
    check_idle(b);
    audio_stop(b);
    for (int i = 0; i < 20; ++i) {
        audio_start(b);
        peer = attach(b);
        expect_format(peer, AUDIO_ROLE_PLAYBACK, 384);
        close(peer); // race the old socket's hangup with a new generation
        peer = attach(b);
        expect_format(peer, AUDIO_ROLE_PLAYBACK, 384);
        audio_stop(b);
        assert(recv(peer, &header, sizeof(header), 0) == 0);
        close(peer);
    }
    audio_destroy(b);
    assert(sleeping == 0 && output.state == AAUDIO_STREAM_STATE_CLOSED);
    puts("ok  peer hangup, reconnect, explicit detach and repeated stop/start");
    return 0;
}
