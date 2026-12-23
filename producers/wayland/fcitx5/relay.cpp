// SPDX-License-Identifier: GPL-3.0-or-later
// Keep KWin's own input method and keyboard layout. Only forward commits to
// the input context that was focused when the outer host received the text.
#include <anland-text-relay-v1-client-protocol.h>
#include <fcitx-utils/event.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addonmanager.h>
#include <fcitx/inputcontext.h>
#include <fcitx/instance.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using namespace fcitx;

// wl_display_connect() would consume the WAYLAND_SOCKET that KWin reserved
// for Fcitx's waylandim frontend. Open a separate control connection.
wl_display *connectHost() {
    const char *path = std::getenv("ANLAND_FCITX_DISPLAY");
    sockaddr_un address{};
    if (!path || *path != '/' || std::strlen(path) >= sizeof(address.sun_path))
        return nullptr;
    address.sun_family = AF_UNIX;
    std::strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return nullptr;
    ucred peer{};
    socklen_t length = sizeof(peer);
    if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) ||
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) || peer.uid != geteuid()) {
        close(fd);
        return nullptr;
    }
    return wl_display_connect_to_fd(fd);
}

class Relay final : public AddonInstance {
    Instance *instance;
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    anland_text_relay_v1 *relay = nullptr;
    uint32_t serial = 0;
    std::unique_ptr<EventSourceIO> source;
    std::unique_ptr<HandlerTableEntry<EventHandler>> enter, leave;

    void flush() {
        if (wl_display_flush(display) >= 0)
            source->setEvents(IOEventFlag::In);
        else if (errno == EAGAIN)
            source->setEvents(IOEventFlags{IOEventFlag::In, IOEventFlag::Out});
        else
            source->setEnabled(false);
    }

    void focus(bool enabled) {
        if (relay && source->isEnabled()) {
            anland_text_relay_v1_focus(relay, ++serial, enabled);
            flush();
        }
    }

    static void commit(void *data, anland_text_relay_v1 *, uint32_t serial, const char *text) {
        auto *self = static_cast<Relay *>(data);
        auto *ic = self->instance->lastFocusedInputContext();
        if (ic && ic->hasFocus() && serial == self->serial)
            ic->commitString(text);
    }

    static void bind(void *data, wl_registry *registry, uint32_t name,
                     const char *interface, uint32_t) {
        auto *self = static_cast<Relay *>(data);
        if (self->relay || std::strcmp(interface, anland_text_relay_v1_interface.name))
            return;
        self->relay = static_cast<anland_text_relay_v1 *>(
            wl_registry_bind(registry, name, &anland_text_relay_v1_interface, 1));
        if (!self->relay)
            return;
        static const anland_text_relay_v1_listener events = {commit};
        anland_text_relay_v1_add_listener(self->relay, &events, self);
        self->focus(self->instance->lastFocusedInputContext() != nullptr);
    }

public:
    explicit Relay(Instance *instance) : instance(instance), display(connectHost()) {
        if (!display || !(registry = wl_display_get_registry(display)))
            return;
        static const wl_registry_listener globals = {bind, [](void *, wl_registry *, uint32_t) {}};
        wl_registry_add_listener(registry, &globals, this);
        source = instance->eventLoop().addIOEvent(
            wl_display_get_fd(display), IOEventFlag::In,
            [this](EventSourceIO *io, int, IOEventFlags events) {
                if (events.test(IOEventFlag::Hup) || events.test(IOEventFlag::Err) ||
                    (events.test(IOEventFlag::In) && wl_display_dispatch(display) < 0)) {
                    io->setEnabled(false);
                    return false;
                }
                flush();
                return true;
            });
        if (!source)
            return;
        enter = instance->watchEvent(EventType::InputContextFocusIn, EventWatcherPhase::Default,
                                     [this](Event &) { focus(true); });
        leave = instance->watchEvent(EventType::InputContextFocusOut, EventWatcherPhase::Default,
                                     [this](Event &) { focus(false); });
        flush();
    }

    ~Relay() override {
        source.reset();
        if (relay)
            anland_text_relay_v1_destroy(relay);
        if (registry)
            wl_registry_destroy(registry);
        if (display)
            wl_display_disconnect(display);
    }
};

class Factory final : public AddonFactory {
public:
    AddonInstance *create(AddonManager *manager) override {
        return new Relay(manager->instance());
    }
};
} // namespace
FCITX_ADDON_FACTORY(Factory)
