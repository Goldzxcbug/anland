#define _GNU_SOURCE
#include "display_consumer.h"
#include "socket_utils.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #expr, errno); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

struct session {
    display_ctx *ctx;
    int control;
    int peers[5];
    int dmabuf;
    int slots;
};

static int64_t now_ms(void)
{
    struct timespec now;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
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

static void receive_hello(struct session *session)
{
    struct ctrl_msg hello;
    int count;
    CHECK(recv_fds(session->control, &hello, sizeof(hello), session->peers, 5, &count)
          == (int)sizeof(hello));
    CHECK(hello.type == CTRL_MSG_CONSUMER_HELLO && hello.size == 0 && count == 5);
}

static struct session open_session_with_caps(uint32_t caps, int slots)
{
    struct session session = { .slots = slots };
    int control[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, control) == 0);
    if (!caps)
        CHECK(connect_to_deamon_with_fd_timeout(&session.ctx, control[0], 100) == 0);
    else
        CHECK(connect_to_deamon_with_fd_timeout_capabilities(&session.ctx, control[0], 100, caps) == 0);
    session.control = control[1];
    receive_hello(&session);
    session.dmabuf = dup(session.peers[3]);
    CHECK(session.dmabuf >= 0);
    CHECK(slots > 0 && slots <= MAX_BUFS);
    int fds[MAX_BUFS];
    struct buf_info infos[MAX_BUFS];
    for (int i = 0; i < slots; ++i) {
        fds[i] = session.dmabuf;
        infos[i] = (struct buf_info){ .width = 640, .height = 480 };
    }
    CHECK(push_dmabufs(session.ctx, fds, infos, slots) == 0);
    return session;
}

static struct session open_session(void)
{
    return open_session_with_caps(0, 1);
}

static void close_peers(struct session *session)
{
    for (int i = 0; i < 5; i++)
        close(session->peers[i]);
}

static void close_session(struct session *session)
{
    close_peers(session);
    close(session->control);
    close(session->dmabuf);
    disconnect(session->ctx);
}

static void fill_send_buffer(int fd)
{
    char data[4096] = {0};
    ssize_t n;
    do {
        n = send(fd, data, sizeof(data), MSG_DONTWAIT);
    } while (n > 0 || (n < 0 && errno == EINTR));
    CHECK(n < 0 && errno == EAGAIN);
}

static void check_control_writes(void)
{
    int control[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, control) == 0);
    struct session session = { .control = control[1] };
    CHECK(connect_to_deamon_with_fd_timeout(&session.ctx, control[0], 50) == 0);
    struct timeval timeout;
    socklen_t len = sizeof(timeout);
    CHECK(getsockopt(control[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, &len) == 0);
    CHECK(timeout.tv_sec == 0 && timeout.tv_usec == 0);
    receive_hello(&session);

    CHECK(set_screen_info(session.ctx, 640, 480, 1, 60000) == 0);
    struct ctrl_msg header;
    struct screen_info screen;
    CHECK(recv_all(session.control, &header, sizeof(header)) == 0);
    CHECK(header.type == CTRL_MSG_SCREEN_INFO && header.size == sizeof(screen));
    CHECK(recv_all(session.control, &screen, sizeof(screen)) == 0);
    CHECK(screen.width == 640 && screen.height == 480 && screen.refresh == 60000);

    fill_send_buffer(control[0]);
    int64_t start = now_ms();
    CHECK(set_screen_info(session.ctx, 640, 480, 1, 60000) == -1 && errno == ETIMEDOUT);
    CHECK(now_ms() - start < 1000);
    close_peers(&session);
    close(session.control);
    disconnect(session.ctx);

    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, control) == 0);
    fill_send_buffer(control[0]);
    start = now_ms();
    CHECK(connect_to_deamon_with_fd_timeout(&session.ctx, control[0], 50) == -1 && errno == ETIMEDOUT);
    CHECK(session.ctx == NULL && now_ms() - start < 1000);
    close(control[1]);
}

static void check_buffer_registration(struct session *session, uint32_t width, uint32_t height)
{
    struct data_msg buffers;
    int dma[MAX_BUFS], received;
    CHECK(recv_fds(session->peers[2], &buffers, sizeof(buffers), dma, MAX_BUFS, &received)
          == (int)sizeof(buffers));
    CHECK(buffers.type == DATA_MSG_BUFS_READY && received == session->slots);
    CHECK(buffers.size == sizeof(struct buf_info) * (size_t)received);
    for (int i = 0; i < received; ++i) {
        struct buf_info info;
        CHECK(recv_all(session->peers[2], &info, sizeof(info)) == 0);
        CHECK(info.width == width && info.height == height);
        close(dma[i]);
    }
}

static void select_frame(struct session *session)
{
    struct ctrl_msg ready = { .type = CTRL_MSG_FDS_READY };
    /* A control header may arrive in multiple writes. */
    CHECK(send_all(session->control, &ready, 1) == 0);
    CHECK(select_dmabuf(session->ctx, 0) == 0);
    int fence;
    CHECK(wait_render_done(session->ctx, -1, &fence) == 0);
    CHECK(send_all(session->control, (const char *)&ready + 1, sizeof(ready) - 1) == 0);
    CHECK(select_dmabuf(session->ctx, 0) == 0);

    check_buffer_registration(session, 640, 480);
}

/* Act as the producer on the five descriptors received in HELLO. */
static void check_selection(struct session *session, uint32_t caps, uint32_t index)
{
    uint32_t words[4];
    size_t count = caps & DISPLAY_CAPABILITY_FRAME_EVENTS ? 3 :
                   caps & DISPLAY_CAPABILITY_IDLE_WAIT ? 2 : 1;
    CHECK(pread(session->peers[3], words, sizeof(words), 0) == (ssize_t)(count * sizeof(*words)));
    CHECK(words[0] == index);
    if (count >= 2)
        CHECK(words[1] == (caps & DISPLAY_CAPABILITY_IDLE_WAIT ? DISPLAY_IDLE_CAPABILITY : 0));
    if (count == 3)
        CHECK(words[2] == DISPLAY_FRAME_EVENTS_CAPABILITY);
}

static void check_no_signal(struct session *session)
{
    struct pollfd fds[] = {
        { .fd = session->peers[0], .events = POLLIN },
        { .fd = session->peers[1], .events = POLLIN },
    };
    CHECK(poll(fds, 2, 0) == 0);
}

static void check_eventfd_selection(struct session *session)
{
    eventfd_t value;
    CHECK(eventfd_read(session->peers[0], &value) == 0 && value == 1);
    check_no_signal(session);
}

/* Start unsignaled so a synchronous fence wait would stall the test. Writing
 * through the original verifies both descriptor identity and borrowed ownership. */
static void check_fence(int original, int copy)
{
    CHECK(copy >= 0 && copy != original && fcntl(copy, F_GETFD) == FD_CLOEXEC);
    eventfd_t value;
    CHECK(eventfd_read(copy, &value) == -1 && errno == EAGAIN);
    CHECK(eventfd_write(original, 17) == 0);
    CHECK(eventfd_read(copy, &value) == 0 && value == 17);
    close(copy);
}

static void complete_frame(struct session *session, uint8_t byte, int source)
{
    CHECK(send_fds(session->peers[1], &byte, 1, &source, source >= 0) == 0);
    int fence;
    CHECK(wait_render_done(session->ctx, -1, &fence) == 1);
    if (source >= 0)
        check_fence(source, fence);
    else
        CHECK(fence == -1);
}

static void check_frame_event(struct session *session, uint8_t expected, int source)
{
    struct pollfd peer = { .fd = session->peers[1], .events = POLLIN };
    CHECK(poll(&peer, 1, 0) == 1 && peer.revents == POLLIN);
    uint8_t byte;
    int fds[2], count;
    CHECK(recv_fds(peer.fd, &byte, 1, fds, 2, &count) == 1);
    CHECK(byte == expected && count == (source >= 0));
    if (count)
        check_fence(source, fds[0]);
}

static void check_legacy_frame_events(void)
{
    const uint32_t caps = DISPLAY_CAPABILITY_IDLE_WAIT | DISPLAY_CAPABILITY_FRAME_EVENTS;
    struct session session = open_session_with_caps(caps, 2);
    select_frame(&session);
    check_eventfd_selection(&session);
    int acquire = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(acquire >= 0);
    /* An older producer can use the idle tag or ignore all extension words. */
    const uint8_t replies[] = { 0, DISPLAY_FRAME_ALLOW_IDLE };
    for (size_t i = 0; i < sizeof(replies); ++i) {
        complete_frame(&session, replies[i], -1);
        CHECK(!display_frame_events_active(session.ctx));
        CHECK(display_queue_result(session.ctx, true) == -1 && errno == EINVAL);
        CHECK(select_dmabuf_with_fence(session.ctx, 1, acquire) == -1 && errno == EINVAL);
        CHECK(fcntl(acquire, F_GETFD) == FD_CLOEXEC);
        CHECK(select_dmabuf(session.ctx, 1) == 0);
        check_selection(&session, caps, 1);
        check_eventfd_selection(&session);
    }
    close(acquire);
    close_session(&session);

    /* A producer byte alone cannot turn on reverse writes. */
    const uint32_t legacy[] = { 0, DISPLAY_CAPABILITY_IDLE_WAIT };
    for (size_t i = 0; i < sizeof(legacy) / sizeof(*legacy); ++i) {
        session = open_session_with_caps(legacy[i], 1);
        select_frame(&session);
        check_selection(&session, legacy[i], 0);
        check_eventfd_selection(&session);
        complete_frame(&session, DISPLAY_FRAME_EVENTS_IDLE, -1);
        CHECK(!display_frame_events_active(session.ctx));
        CHECK(select_dmabuf(session.ctx, 0) == 0);
        check_eventfd_selection(&session);
        close_session(&session);
    }
}

static void check_legacy_completion(void)
{
    /* The APK offers both extensions. A producer that never opts in must
     * still see eventfd selections and the legacy handling of extra fds. */
    const uint32_t caps[] = { 0, DISPLAY_CAPABILITY_IDLE_WAIT | DISPLAY_CAPABILITY_FRAME_EVENTS };
    for (size_t i = 0; i < sizeof(caps) / sizeof(*caps); ++i) {
        struct session session = open_session_with_caps(caps[i], 1);
        select_frame(&session);
        check_eventfd_selection(&session);
        int source = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        CHECK(source >= 0);
        int sent[] = {source, source, source};
        CHECK(send_fds(session.peers[1], "\0", 1, sent, 3) == 0);
        int fence;
        CHECK(wait_render_done(session.ctx, -1, &fence) == 1);
        check_fence(source, fence);
        CHECK(!display_frame_events_active(session.ctx));
        CHECK(select_dmabuf(session.ctx, 0) == 0);
        check_eventfd_selection(&session);
        /* A half-close on the control channel does not discard a legacy
         * completion that is already available on the fence channel. */
        CHECK(shutdown(session.control, SHUT_WR) == 0);
        complete_frame(&session, 0, source);
        close(source);
        close_session(&session);
    }
}

static void check_frame_events(void)
{
    const uint32_t caps = DISPLAY_CAPABILITY_IDLE_WAIT | DISPLAY_CAPABILITY_FRAME_EVENTS;
    struct session session = open_session_with_caps(caps, 2);
    int render = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int acquire = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(render >= 0 && acquire >= 0);
    select_frame(&session);
    check_selection(&session, caps, 0);
    check_eventfd_selection(&session);
    CHECK(!display_frame_events_active(session.ctx));
    complete_frame(&session, DISPLAY_FRAME_EVENTS_IDLE, render);
    CHECK(display_frame_events_active(session.ctx));

    /* The result belongs to the completed frame, even across an empty wait. */
    int fence;
    CHECK(wait_render_done(session.ctx, -1, &fence) == 0 && fence == -1);
    CHECK(select_dmabuf(session.ctx, 1) == -1 && errno == EBUSY);
    CHECK(select_dmabuf_with_fence(session.ctx, 1, acquire) == -1 && errno == EBUSY);
    check_selection(&session, caps, 0);
    check_no_signal(&session);
    CHECK(display_queue_result(session.ctx, true) == 0);
    CHECK(display_queue_result(session.ctx, false) == -1 && errno == EINVAL);
    CHECK(select_dmabuf_with_fence(session.ctx, 1, acquire) == 0);
    CHECK(select_dmabuf(session.ctx, 0) == -1 && errno == EBUSY);
    CHECK(display_queue_result(session.ctx, true) == -1 && errno == EINVAL);
    check_selection(&session, caps, 1);
    check_frame_event(&session, DISPLAY_EVENT_QUEUED, -1);
    check_frame_event(&session, DISPLAY_EVENT_ACQUIRE | 1, acquire);
    check_no_signal(&session);

    complete_frame(&session, DISPLAY_FRAME_EVENTS, -1);
    CHECK(display_queue_result(session.ctx, false) == 0);
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    check_selection(&session, caps, 0);
    check_frame_event(&session, DISPLAY_EVENT_DROPPED, -1);
    check_frame_event(&session, 0, -1);
    check_no_signal(&session);

    /* A disconnected data peer must also break an indefinite frame wait. */
    complete_frame(&session, DISPLAY_FRAME_EVENTS_IDLE, -1);
    CHECK(display_queue_result(session.ctx, true) == 0);
    CHECK(select_dmabuf(session.ctx, 1) == 0);
    CHECK(shutdown(session.peers[2], SHUT_RDWR) == 0);
    int64_t start = now_ms();
    CHECK(wait_render_done(session.ctx, -1, &fence) == -1 && fence == -1);
    CHECK(now_ms() - start < 1000 && !display_frame_events_active(session.ctx));
    close(acquire);
    close(render);
    close_session(&session);
}

static void restart_frame_channel(struct session *session)
{
    CHECK(!display_frame_events_active(session->ctx));
    close_peers(session);
    CHECK(select_dmabuf(session->ctx, 0) == 0);
    receive_hello(session);
    select_frame(session);
    CHECK(!display_frame_events_active(session->ctx));
    CHECK(display_queue_result(session->ctx, false) == -1 && errno == EINVAL);
    check_selection(session, DISPLAY_CAPABILITY_FRAME_EVENTS, 0);
    check_eventfd_selection(session);
}

static void check_frame_event_reconnect(void)
{
    /* Offer frame events independently of idle support. Keep the same control
     * connection while producers come and go at different protocol stages. */
    struct session session = open_session_with_caps(DISPLAY_CAPABILITY_FRAME_EVENTS, 1);
    int source = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(source >= 0);
    select_frame(&session);
    check_eventfd_selection(&session);
    unsigned open_fds = count_fds();

    /* Losing the data channel with an outstanding queue result must clear it. */
    complete_frame(&session, DISPLAY_FRAME_EVENTS, -1);
    CHECK(display_frame_events_active(session.ctx));
    CHECK(shutdown(session.peers[2], SHUT_RDWR) == 0);
    struct OutputEvent event;
    CHECK(poll_output_event(session.ctx, &event, 100) == -1);
    restart_frame_channel(&session);

    /* Either failed reverse write retires the channel. */
    complete_frame(&session, DISPLAY_FRAME_EVENTS, -1);
    CHECK(shutdown(session.peers[1], SHUT_RDWR) == 0);
    CHECK(display_queue_result(session.ctx, true) == -1);
    restart_frame_channel(&session);
    complete_frame(&session, DISPLAY_FRAME_EVENTS, -1);
    CHECK(display_queue_result(session.ctx, true) == 0);
    check_frame_event(&session, DISPLAY_EVENT_QUEUED, -1);
    CHECK(shutdown(session.peers[1], SHUT_RDWR) == 0);
    CHECK(select_dmabuf_with_fence(session.ctx, 0, source) == -1);
    CHECK(fcntl(source, F_GETFD) == FD_CLOEXEC);
    restart_frame_channel(&session);

    /* A legacy completion on a negotiated channel is invalid. Discard its
     * fence, then accept a legacy producer on the next fresh channel. */
    complete_frame(&session, DISPLAY_FRAME_EVENTS, -1);
    CHECK(display_queue_result(session.ctx, false) == 0);
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    check_frame_event(&session, DISPLAY_EVENT_DROPPED, -1);
    check_frame_event(&session, 0, -1);
    CHECK(send_fds(session.peers[1], "\0", 1, &source, 1) == 0);
    int fence;
    CHECK(wait_render_done(session.ctx, -1, &fence) == -1 && errno == EPROTO && fence == -1);
    restart_frame_channel(&session);
    CHECK(count_fds() == open_fds);
    /* An extra descriptor can hide in CMSG padding or truncate the payload.
     * Neither case can be accepted as a successfully rendered frame. */
    const int surplus[] = { source, source, source, source };
    const uint8_t done = DISPLAY_FRAME_EVENTS;
    for (int count = 2; count <= 4; count += 2) {
        CHECK(send_fds(session.peers[1], &done, 1, surplus, count) == 0);
        CHECK(wait_render_done(session.ctx, -1, &fence) == -1 && errno == EPROTO && fence == -1);
        restart_frame_channel(&session);
        CHECK(count_fds() == open_fds);
    }
    complete_frame(&session, 0, -1);
    CHECK(!display_frame_events_active(session.ctx));
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    check_eventfd_selection(&session);
    close(source);
    close_session(&session);
}

static void check_frame_event_interrupt(void)
{
    struct session session = open_session_with_caps(DISPLAY_CAPABILITY_FRAME_EVENTS, 1);
    select_frame(&session);
    complete_frame(&session, DISPLAY_FRAME_EVENTS, -1);
    CHECK(display_frame_events_active(session.ctx));
    interrupt_display(session.ctx);
    CHECK(!display_frame_events_active(session.ctx));
    CHECK(display_queue_result(session.ctx, true) == -1 && errno == ENOTCONN);
    CHECK(select_dmabuf(session.ctx, 0) == -1);
    uint8_t reply;
    CHECK(recv(session.peers[1], &reply, 1, MSG_DONTWAIT) == 0);
    close_session(&session);
}

static void check_active_buffer_registration(void)
{
    struct session session = open_session();
    select_frame(&session);
    int fence;
    CHECK(send_all(session.peers[1], "F", 1) == 0);
    CHECK(wait_render_done(session.ctx, -1, &fence) == 1 && fence == -1);

    struct buf_info info = { .width = 1280, .height = 720 };
    CHECK(push_dmabufs(session.ctx, &session.dmabuf, &info, 1) == 0);
    check_buffer_registration(&session, 1280, 720);
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    CHECK(send_all(session.peers[1], "F", 1) == 0);
    CHECK(wait_render_done(session.ctx, -1, &fence) == 1 && fence == -1);
    close_session(&session);
}

static void check_frames_and_stop(void)
{
    struct session session = open_session();
    int fence = 42;
    CHECK(wait_render_done(session.ctx, -1, &fence) == 0 && fence == -1);
    /* The fence out-parameter is mandatory. */
    CHECK(wait_render_done(session.ctx, -1, NULL) == -1 && errno == EINVAL);
    select_frame(&session);

    /* A surplus SCM_RIGHTS descriptor can fit in the alignment padding. */
    int source = eventfd(0, EFD_CLOEXEC);
    CHECK(source >= 0);
    int sent[] = { source, source };
    CHECK(send_fds(session.peers[1], "F", 1, sent, 2) == 0);
    CHECK(wait_render_done(session.ctx, -1, &fence) == 1 && fence >= 0);
    CHECK(fcntl(fence, F_GETFD) == FD_CLOEXEC);
    CHECK(eventfd_write(source, 3) == 0);
    eventfd_t value;
    CHECK(eventfd_read(fence, &value) == 0 && value == 3);
    close(fence);
    close(source);

    CHECK(select_dmabuf(session.ctx, 0) == 0);
    CHECK(send_all(session.peers[1], "F", 1) == 0);
    CHECK(wait_render_done(session.ctx, -1, &fence) == 1 && fence == -1);

    CHECK(select_dmabuf(session.ctx, 0) == 0);
    int stop = eventfd(1, EFD_CLOEXEC);
    CHECK(stop >= 0);
    /* When both fds are ready, stop wins and no fence is handed to the caller. */
    CHECK(send_all(session.peers[1], "F", 1) == 0);
    CHECK(wait_render_done(session.ctx, stop, &fence) == -1 && fence == -1);
    /* The aborted frame must be dropped, not polled again on the next call. */
    int64_t start = now_ms();
    CHECK(wait_render_done(session.ctx, -1, &fence) == 0 && fence == -1);
    CHECK(now_ms() - start < 1000);
    close(stop);
    close_session(&session);
}

/* A read timeout means "no output event yet"; it must never retire a live
 * channel (a lost session would turn the next select_dmabuf into a failure). */
static void check_output_timeout_keeps_channel(void)
{
    struct session session = open_session();
    select_frame(&session);
    struct OutputEvent event;
    for (int i = 0; i < 3; i++) {
        CHECK(poll_output_event(session.ctx, &event, 10) == 0);
        CHECK(get_data_fd(session.ctx) >= 0);
    }
    int fence;
    CHECK(send_all(session.peers[1], "F", 1) == 0);
    CHECK(wait_render_done(session.ctx, -1, &fence) == 1 && fence == -1);
    close_session(&session);
}

static void *stop_after_delay(void *arg)
{
    struct session *session = arg;
    usleep(30000);
    interrupt_display(session->ctx);
    return NULL;
}

static void *read_event(void *arg)
{
    struct session *session = arg;
    struct OutputEvent event;
    CHECK(poll_output_event(session->ctx, &event, -1) == -1);
    return NULL;
}

static void check_interrupt(void)
{
    struct session session = open_session();
    select_frame(&session);
    /* The event reader can be stuck partway through a header. */
    CHECK(send_all(session.peers[2], "X", 1) == 0);
    pthread_t stopper, reader;
    CHECK(pthread_create(&reader, NULL, read_event, &session) == 0);
    CHECK(pthread_create(&stopper, NULL, stop_after_delay, &session) == 0);
    int fence;
    int64_t start = now_ms();
    CHECK(wait_render_done(session.ctx, -1, &fence) == -1 && fence == -1);
    CHECK(pthread_join(reader, NULL) == 0);
    CHECK(pthread_join(stopper, NULL) == 0);
    CHECK(now_ms() - start < 1000);
    close_session(&session);
}

static void *signal_stop_fd(void *arg)
{
    int stop = *(int *)arg;
    usleep(30000);
    CHECK(eventfd_write(stop, 1) == 0);
    return NULL;
}

static void check_stop_fd_wakeup(void)
{
    struct session session = open_session();
    select_frame(&session);
    int stop = eventfd(0, EFD_CLOEXEC);
    CHECK(stop >= 0);
    pthread_t signaler;
    CHECK(pthread_create(&signaler, NULL, signal_stop_fd, &stop) == 0);
    int fence;
    int64_t start = now_ms();
    CHECK(wait_render_done(session.ctx, stop, &fence) == -1 && fence == -1);
    CHECK(now_ms() - start < 1000);
    CHECK(pthread_join(signaler, NULL) == 0);
    close(stop);
    close_session(&session);
}

static void count_callback(void *counter)
{
    ++*(int *)counter;
}

static void check_timeout_and_reconnect(void)
{
    struct session session = open_session();
    int fallbacks = 0, connections = 0;
    set_fallback_callback(session.ctx, count_callback, &fallbacks);
    set_exit_fallback_callback(session.ctx, count_callback, &connections);
    select_frame(&session);
    int old_audio = dup_display_audio_fd(session.ctx);
    CHECK(old_audio >= 0);

    /* An unsolicited idle byte must not disable a legacy caller's watchdog. */
    check_selection(&session, 0, 0);
    complete_frame(&session, DISPLAY_FRAME_ALLOW_IDLE, -1);
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    int fence;
    int64_t start = now_ms();
    CHECK(wait_render_done(session.ctx, -1, &fence) == -1 && fence == -1);
    CHECK(now_ms() - start >= 4900);
    CHECK(now_ms() - start < 7000);
    CHECK(recv(old_audio, &fence, sizeof(fence), MSG_DONTWAIT) == 0);

    close_peers(&session);
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    CHECK(fallbacks == 1 && connections == 1);
    receive_hello(&session);
    select_frame(&session);
    check_selection(&session, 0, 0);
    CHECK(fallbacks == 1 && connections == 2);

    int new_audio = dup_display_audio_fd(session.ctx);
    CHECK(new_audio >= 0);
    CHECK(send_all(session.peers[4], "A", 1) == 0);
    char packet;
    CHECK(recv(new_audio, &packet, 1, MSG_DONTWAIT) == 1 && packet == 'A');
    CHECK(recv(old_audio, &packet, 1, MSG_DONTWAIT) == 0);
    close(old_audio);
    close(new_audio);
    close_session(&session);
}

/* A rebuild reports the loss once. If the rebuilt control channel then dies before
 * the daemon answers, that is the same loss and must not reach fallback_cb again --
 * even though the two reports happen in different prepare_channel() calls. */
static void check_single_fallback_per_rebuild(void)
{
    struct session session = open_session();
    int fallbacks = 0, connections = 0;
    set_fallback_callback(session.ctx, count_callback, &fallbacks);
    set_exit_fallback_callback(session.ctx, count_callback, &connections);
    select_frame(&session);

    /* Kill the data channel so the next registration retires it. */
    struct buf_info info = { .width = 640, .height = 480 };
    close_peers(&session);
    for (int i = 0; i < 5; i++)
        session.peers[i] = -1;
    CHECK(push_dmabufs(session.ctx, &session.dmabuf, &info, 1) == -1);

    /* The rebuild reports the loss once and leaves the channel WAITING. */
    CHECK(select_dmabuf(session.ctx, 0) == 0);
    CHECK(fallbacks == 1);

    /* The rebuilt control channel dies before the daemon answered: same loss. */
    close(session.control);
    session.control = -1;
    CHECK(select_dmabuf(session.ctx, 0) == -1);
    CHECK(fallbacks == 1);
    close_session(&session);
}

static void check_write_timeout(void)
{
    struct session session = open_session();
    select_frame(&session);
    const size_t size = 1024 * 1024;
    char *payload = calloc(1, size);
    CHECK(payload);
    struct InputEvent event = { .type = INPUT_TYPE_CLIPBOARD, .clipboard.size = size };
    int64_t start = now_ms();
    CHECK(push_input_event_with_length(session.ctx, &event, payload, size) == -1);
    CHECK(now_ms() - start < 1000);
    free(payload);
    close_session(&session);
}

int main(void)
{
    unsigned original = count_fds();
    check_control_writes();
    check_active_buffer_registration();
    check_frames_and_stop();
    check_legacy_frame_events();
    check_legacy_completion();
    check_frame_events();
    check_frame_event_reconnect();
    check_frame_event_interrupt();
    check_output_timeout_keeps_channel();
    check_interrupt();
    check_stop_fd_wakeup();
    check_timeout_and_reconnect();
    check_single_fallback_per_rebuild();
    check_write_timeout();
    CHECK(count_fds() == original);
    return 0;
}
