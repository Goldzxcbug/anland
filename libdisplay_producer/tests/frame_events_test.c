/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Use the real daemon and producer. A wire-level consumer can also send
 * malformed SCM_RIGHTS records that the consumer library would reject. */
#define _GNU_SOURCE
#include "anland_device.h"
#include "display_daemon.h"
#include "protocol.h"
#include "socket_utils.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #expr, errno); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static char directory[] = "/tmp/anland-frame-events-XXXXXX", path[108];
static const struct screen_info mode = {16, 16, 1, 60000};
static const uint32_t offers[] = {0, DISPLAY_IDLE_CAPABILITY, DISPLAY_FRAME_EVENTS_CAPABILITY};
static anland_device *device;
static int control;

struct peer {
    int ready, fence, data, index, audio;
};

static void cleanup(void)
{
    unlink(path);
    rmdir(directory);
}

static unsigned count_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    CHECK(dir);
    unsigned count = 0;
    while (readdir(dir))
        count++;
    closedir(dir);
    return count;
}

static void *run_daemon(void *arg)
{
    daemon_run(arg);
    return NULL;
}

static int channel(int type, int *remote)
{
    int pair[2];
    CHECK(socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, pair) == 0);
    *remote = pair[1];
    return pair[0];
}

static void send_pool(int fd)
{
    const struct buf_info info[] = {
        {.width = 16, .height = 16, .stride = 64, .format = 1},
        {.width = 16, .height = 16, .stride = 64, .format = 1},
    };
    int buffers[2];
    for (int i = 0; i < 2; ++i) {
        buffers[i] = memfd_create("frame", MFD_CLOEXEC);
        CHECK(buffers[i] >= 0 && !ftruncate(buffers[i], 16 * 64));
    }
    struct data_msg header = {.type = DATA_MSG_BUFS_READY, .size = sizeof(info)};
    CHECK(!send_fds(fd, &header, sizeof(header), buffers, 2));
    CHECK(!send_all(fd, info, sizeof(info)));
    close(buffers[0]);
    close(buffers[1]);
}

/* Re-deposit fresh channels on the same daemon connection after each test.
 * The first target is always selected via eventfd, even with events enabled. */
static struct peer connect_peer(const uint32_t *words, size_t size, bool primary)
{
    int fds[5];
    struct peer p = {.ready = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK),
                     .index = memfd_create("buf_select", MFD_CLOEXEC), .audio = -1};
    CHECK(p.ready >= 0 && p.index >= 0);
    CHECK(pwrite(p.index, words, size, 0) == (ssize_t)size);
    fds[0] = dup(p.ready);
    p.fence = channel(SOCK_STREAM, &fds[1]);
    p.data = channel(SOCK_STREAM, &fds[2]);
    fds[3] = dup(p.index);
    CHECK(fds[0] >= 0 && fds[3] >= 0);
    if (primary) {
        p.audio = channel(SOCK_SEQPACKET, &fds[4]);
        struct ctrl_msg hello = {.type = CTRL_MSG_CONSUMER_HELLO};
        CHECK(!send_fds(control, &hello, sizeof(hello), fds, 5));
        for (int i = 0; i < 5; ++i)
            close(fds[i]);
        if (!device) {
            struct ctrl_msg screen = {.type = CTRL_MSG_SCREEN_INFO, .size = sizeof(mode)};
            CHECK(!send_all(control, &screen, sizeof(screen)));
            CHECK(!send_all(control, &mode, sizeof(mode)));
            device = anland_device_open_deferred_at(path);
        }
    } else {
        device = anland_device_open_from_fds(fds, &mode, "secondary");
    }
    CHECK(device && !anland_device_is_connected(device));
    CHECK(anland_device_enable_frame_events(device) == -1);
    send_pool(p.data);
    while (anland_device_connect(device) < 0) {
        CHECK(errno == EAGAIN);
        bool writable;
        int fd = anland_device_connect_fd(device, &writable);
        struct pollfd wait = {.fd = fd, .events = writable ? POLLOUT : POLLIN};
        CHECK(fd >= 0 && poll(&wait, 1, 2000) == 1 && (wait.revents & wait.events));
    }
    if (primary) {
        struct ctrl_msg ready;
        CHECK(!recv_all(control, &ready, sizeof(ready)));
        CHECK(ready.type == CTRL_MSG_FDS_READY && !ready.size);
    }
    CHECK(anland_device_is_primary(device) == primary && anland_device_fb_count(device) == 2);
    CHECK(!eventfd_write(p.ready, 1));
    CHECK(anland_device_poll_buffer_ready(device, 0) == 1);
    eventfd_t value;
    CHECK(!eventfd_read(anland_device_buffer_ready_fd(device), &value) && value == 1);
    CHECK(anland_device_current_fb_raw(device) == 0);
    return p;
}

static void retire(struct peer p)
{
    anland_device_force_fallback(device);
    CHECK(!anland_device_is_connected(device) && anland_device_current_fb_raw(device) == -1);
    CHECK(anland_device_enable_frame_events(device) == -1);
    int event, acquire = 42;
    CHECK(anland_device_read_frame_event(device, &event, &acquire) == -1 &&
          errno == EINVAL && acquire == -1);
    close(p.ready);
    close(p.fence);
    close(p.data);
    close(p.index);
    if (p.audio >= 0)
        close(p.audio);
}

static void flip(struct peer p, uint8_t expected)
{
    CHECK(!anland_device_commit(device, anland_device_current_fb_raw(device)));
    CHECK(!anland_device_pageflip(device, -1, NULL, NULL));
    uint8_t byte;
    CHECK(recv(p.fence, &byte, 1, MSG_DONTWAIT) == 1 && byte == expected);
}

static void expect_event(int expected)
{
    int event, acquire = 42;
    CHECK(anland_device_read_frame_event(device, &event, &acquire) == 1);
    CHECK(event == expected && acquire == -1);
}

static void test_queue(void)
{
    struct peer p = connect_peer(offers, sizeof(offers), true);
    CHECK(anland_device_enable_idle(device));
    int events = anland_device_enable_frame_events(device);
    CHECK(events >= 0 && events == anland_device_enable_frame_events(device));
    int ev, acquire = 42;
    CHECK(anland_device_read_frame_event(device, &ev, &acquire) == 0 && acquire == -1);
    flip(p, DISPLAY_FRAME_EVENTS_IDLE);

    /* Queue result and target are consecutive bytes on a stream. The fd
     * must stay with the second byte, even if both were waiting together. */
    uint32_t index = 1;
    CHECK(pwrite(p.index, &index, sizeof(index), 0) == sizeof(index));
    uint8_t queued = DISPLAY_EVENT_QUEUED, slot = DISPLAY_EVENT_ACQUIRE | 1;
    int source = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(source >= 0 && !send_all(p.fence, &queued, 1));
    CHECK(!send_fds(p.fence, &slot, 1, &source, 1));
    struct pollfd readable = {.fd = events, .events = POLLIN};
    CHECK(poll(&readable, 1, 0) == 1 && readable.revents == POLLIN);
    CHECK(anland_device_poll_buffer_ready(device, 0) == 0);
    /* Bad arguments must not consume the next event. */
    CHECK(anland_device_read_frame_event(device, NULL, &acquire) == -1 &&
          errno == EINVAL && acquire == -1);
    CHECK(anland_device_read_frame_event(device, &ev, NULL) == -1 && errno == EINVAL);
    expect_event(ANLAND_DEVICE_QUEUED);
    CHECK(anland_device_read_frame_event(device, &ev, &acquire) == 1);
    CHECK(ev == 1 && acquire >= 0 && fcntl(acquire, F_GETFD) == FD_CLOEXEC);
    eventfd_t value;
    CHECK(eventfd_read(acquire, &value) == -1 && errno == EAGAIN);
    CHECK(!eventfd_write(source, 7) && !eventfd_read(acquire, &value) && value == 7);
    close(source);

    /* The reverse events share a full-duplex socket with the producer's
     * render fence. Queueing a result must not consume that fence. */
    int done = eventfd(11, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(done >= 0 && !anland_device_commit(device, 1));
    CHECK(!anland_device_pageflip(device, done, NULL, NULL));
    CHECK(fcntl(done, F_GETFD) == -1 && errno == EBADF);
    /* A drop can be followed by another selection of the same slot. */
    const uint8_t pair[] = {DISPLAY_EVENT_DROPPED, 1};
    CHECK(!send_all(p.fence, pair, sizeof(pair)));
    expect_event(ANLAND_DEVICE_DROPPED);
    expect_event(1);
    int empty;
    CHECK(anland_device_read_frame_event(device, &ev, &empty) == 0 && empty == -1);
    uint8_t byte;
    int received;
    CHECK(recv_fds(p.fence, &byte, 1, &done, 1, &received) == 1);
    CHECK(received == 1 && byte == DISPLAY_FRAME_EVENTS_IDLE);
    CHECK(!eventfd_read(done, &value) && value == 11);
    close(done);
    retire(p);
    CHECK(fcntl(events, F_GETFD) == -1 && errno == EBADF);
    CHECK(!close(acquire)); /* Returned fd outlives the borrowed socket. */
}

static void test_invalid(void)
{
    static const struct {
        uint8_t byte;
        uint32_t index;
        int count;
    } cases[] = {
        {0xff, 0, 0},                              /* Unknown event. */
        {0x82, 0, 0},                              /* Unknown queue result. */
        {2, 2, 0},                                 /* Outside this pool. */
        {1, 0, 0},                                 /* Disagrees with shared index. */
        {0, UINT32_MAX, 0},                        /* Must use the raw index. */
        {DISPLAY_EVENT_ACQUIRE | 1, 0, 1},         /* Mismatch with fd. */
        {DISPLAY_EVENT_ACQUIRE, 0, 0},             /* Missing fd. */
        {0, 0, 1},                                 /* Unsolicited fd. */
        {DISPLAY_EVENT_ACQUIRE, 0, 2},             /* May fit CMSG padding. */
        {DISPLAY_EVENT_ACQUIRE, 0, 8},             /* MSG_CTRUNC. */
        {DISPLAY_EVENT_QUEUED, 0, 1},              /* Results never carry fds. */
        {DISPLAY_EVENT_DROPPED | DISPLAY_EVENT_ACQUIRE, 0, 1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        struct peer p = connect_peer(offers, sizeof(offers), true);
        CHECK(anland_device_enable_frame_events(device) >= 0);
        flip(p, DISPLAY_FRAME_EVENTS);
        if (!(cases[i].byte & 0x80)) {
            uint8_t result = DISPLAY_EVENT_QUEUED;
            CHECK(!send_all(p.fence, &result, 1));
            expect_event(ANLAND_DEVICE_QUEUED);
        }
        CHECK(pwrite(p.index, &cases[i].index, sizeof(uint32_t), 0) == sizeof(uint32_t));
        int fds[8];
        for (int j = 0; j < cases[i].count; ++j)
            fds[j] = p.ready;
        CHECK(!send_fds(p.fence, &cases[i].byte, 1, fds, cases[i].count));
        int event, acquire = 42;
        CHECK(anland_device_read_frame_event(device, &event, &acquire) == -1);
        CHECK(errno == EPROTO && acquire == -1);
        retire(p);
    }
}

static void test_disconnect(void)
{
    /* EOF can arrive while waiting for a result or between result and slot. */
    for (int queued = 0; queued <= 1; ++queued) {
        struct peer p = connect_peer(offers, sizeof(offers), true);
        CHECK(anland_device_enable_frame_events(device) >= 0);
        flip(p, DISPLAY_FRAME_EVENTS);
        const uint8_t ack = DISPLAY_EVENT_QUEUED;
        if (queued)
            CHECK(!send_all(p.fence, &ack, 1));
        CHECK(!shutdown(p.fence, SHUT_WR));
        if (queued)
            expect_event(ANLAND_DEVICE_QUEUED);
        int event, acquire = 42;
        CHECK(anland_device_read_frame_event(device, &event, &acquire) == -1);
        CHECK(errno == ECONNRESET && acquire == -1);
        retire(p);
    }
}

static void test_compatibility(void)
{
    /* An offer alone cannot change an old producer's render-done byte. */
    struct peer p = connect_peer(offers, sizeof(offers), true);
    flip(p, 0);
    int done = eventfd(3, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(done >= 0 && !anland_device_commit(device, 0));
    CHECK(!anland_device_pageflip(device, done, NULL, NULL));
    CHECK(fcntl(done, F_GETFD) == -1 && errno == EBADF);
    uint8_t byte;
    int received;
    CHECK(recv_fds(p.fence, &byte, 1, &done, 1, &received) == 1);
    CHECK(byte == 0 && received == 1);
    eventfd_t value;
    CHECK(!eventfd_read(done, &value) && value == 3);
    close(done);
    retire(p);

    /* The two capabilities are independent. Unknown tags are not offers. */
    const uint32_t events_only[] = {0, 0, DISPLAY_FRAME_EVENTS_CAPABILITY};
    p = connect_peer(events_only, sizeof(events_only), true);
    CHECK(!anland_device_enable_idle(device) && anland_device_enable_frame_events(device) >= 0);
    flip(p, DISPLAY_FRAME_EVENTS);
    retire(p);
    const uint32_t unknown[] = {0, 0, DISPLAY_FRAME_EVENTS_CAPABILITY + 1};
    p = connect_peer(unknown, sizeof(unknown), true);
    CHECK(anland_device_enable_frame_events(device) == -1);
    flip(p, 0);
    retire(p);

    /* Reusing a device with a one- or two-word consumer (or a truncated
     * third word) must never preserve a previous connection's opt-in. */
    const size_t lengths[] = {sizeof(uint32_t), 2 * sizeof(uint32_t), sizeof(offers) - 1};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(*lengths); ++i) {
        p = connect_peer(offers, lengths[i], true);
        CHECK(anland_device_enable_frame_events(device) == -1);
        CHECK(anland_device_enable_idle(device) == (i != 0));
        flip(p, i ? DISPLAY_FRAME_ALLOW_IDLE : 0);
        retire(p);
    }
    anland_device_close(device);
    device = NULL;

    /* A secondary is never eligible, even with a primary's capability tags. */
    p = connect_peer(offers, sizeof(offers), false);
    CHECK(anland_device_direct_fence_fd(device) >= 0);
    CHECK(anland_device_enable_frame_events(device) == -1);
    CHECK(!anland_device_enable_idle(device));
    flip(p, 0);
    retire(p);
    anland_device_close(device);
}

int main(void)
{
    const unsigned before = count_fds();
    CHECK(mkdtemp(directory));
    CHECK(snprintf(path, sizeof(path), "%s/socket", directory) < (int)sizeof(path));
    CHECK(!atexit(cleanup));
    daemon_ctx *daemon;
    CHECK(!daemon_create(&daemon, path));
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, run_daemon, daemon));
    control = connect_unix(path);
    CHECK(control >= 0);
    test_queue();
    test_invalid();
    test_disconnect();
    test_compatibility();
    daemon_stop(daemon);
    close(control);
    CHECK(!pthread_join(worker, NULL));
    daemon_destroy(daemon);
    CHECK(count_fds() == before);
    return 0;
}
