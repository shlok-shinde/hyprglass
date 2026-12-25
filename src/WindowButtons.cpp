#include "WindowButtons.hpp"
#include "Genie.hpp"
#include "Globals.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <functional>
#include <unordered_map>
#include <vector>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowBackend.hpp>
#include <hyprland/src/desktop/view/window/WindowFullscreenPolicy.hpp>
#include <hyprland/src/devices/IKeyboard.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/devices/ITouch.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/ipc/s2/S2.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/target/WindowTarget.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/protocols/XDGShell.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>

namespace WindowButtons {

namespace {

    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    // A request this soon after a click or key press in the same window is the
    // user's. One that comes on its own (an app restoring its saved state as it
    // starts, a game minimizing itself when it loses focus) is left alone.
    constexpr auto USER_WINDOW = 1500ms;
    // How long an app gets to pick its own size before a stand-in is used
    constexpr auto PROBE_TIMEOUT = 400ms;
    // How long the shell gets to pour a window into its dock icon
    constexpr auto SHELL_TIMEOUT = 450ms;
    // A size the app picks this close to the whole work area is no smaller
    // than its tile: the stand-in is used instead
    constexpr double MAX_SHARE = 0.92;

    struct SWatched {
        PHLWINDOWREF        window;
        CHyprSignalListener stateRequest;
    };
    std::vector<SWatched> s_watched;

    struct {
        PHLWINDOWREF      window;
        Clock::time_point at;
    } s_lastInput;

    struct SProbe {
        PHLWINDOWREF        window;
        CHyprSignalListener commit;
        bool                done = false;
    };
    std::vector<UP<SProbe>> s_probes;

    // The size a window floated at when its button last tiled it: the next
    // press floats it at that size again (the user may have resized it).
    // Hyprland's own record can't tell: a window floats for a moment while it
    // opens, at the size of the screen.
    std::vector<std::pair<PHLWINDOWREF, Vector2D>> s_floatedAt;

    std::vector<SP<CEventLoopTimer>>          s_timers;
    std::unordered_map<std::string, Vector2D> s_naturalSize; // by app id, for this session

    struct {
        uint64_t    minimize = 0, maximize = 0, ignored = 0, probes = 0, probeTimeouts = 0, fallbacks = 0;
        std::string last = "none";
    } s_stats;

    std::string describe(const PHLWINDOW& window) {
        return std::format("0x{:x} {}", reinterpret_cast<uintptr_t>(window.get()), window->metadata().appID());
    }

    // Runs `fn` on a later turn of the event loop, never from inside the
    // signal that asked for it. Shutdown drops whatever hasn't run.
    void after(std::chrono::milliseconds delay, std::function<void()> fn) {
        auto timer = makeShared<CEventLoopTimer>(
            delay,
            [fn = std::move(fn)](SP<CEventLoopTimer> self, void*) {
                const auto run = fn;
                std::erase(s_timers, self);
                g_pEventLoopManager->removeTimer(self);
                run();
            },
            nullptr);
        s_timers.push_back(timer);
        g_pEventLoopManager->addTimer(timer);
    }

    void noteInput(const PHLWINDOW& window) {
        s_lastInput = {.window = window ? PHLWINDOWREF{window} : PHLWINDOWREF{}, .at = Clock::now()};
    }

    bool userAsked(const PHLWINDOW& window) {
        return s_lastInput.window.lock() == window && Clock::now() - s_lastInput.at < USER_WINDOW;
    }

    PHLWINDOW windowUnderPointer() {
        return Desktop::viewState()->hitTest().windowAt(Pointer::mgr()->position(),
                                                        Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
    }

    // ---- minimize ----------------------------------------------------------

    void minimize(const PHLWINDOW& window) {
        ++s_stats.minimize;
        s_stats.last = "minimize " + describe(window);
        // What Hyprland says when a taskbar asks: the shell knows where the
        // app's dock icon is and pours the window into it
        IPC::Socket2::sock()->postEvent({.event = "minimized", .data = std::format("{:x},1", reinterpret_cast<uintptr_t>(window.get()))});
        Event::bus()->m_events.window.minimize.emit(window, true);

        after(SHELL_TIMEOUT, [ref = PHLWINDOWREF{window}] {
            const auto window = ref.lock();
            if (!window || !window->mapped() || Genie::minimizedOrMinimizing(window))
                return;
            ++s_stats.fallbacks;
            Genie::minimizeToBottom(window);
        });
    }

    // ---- maximize ----------------------------------------------------------

    CBox workAreaOf(const PHLWINDOW& window) {
        if (const auto space = window->windowTarget() ? window->windowTarget()->space() : nullptr)
            return space->workArea(true);
        if (const auto monitor = window->m_monitor.lock())
            return monitor->logicalBox();
        return {};
    }

    // The app's own size when it fits, else two thirds of the screen
    Vector2D floatingSize(const PHLWINDOW& window, std::optional<Vector2D> natural) {
        const auto area  = workAreaOf(window);
        const auto fits  = [&](const Vector2D& s) { return s.x >= 120 && s.y >= 80 && s.x <= area.w * MAX_SHARE && s.y <= area.h * MAX_SHARE; };
        Vector2D   size  = natural && fits(*natural) ? *natural : Vector2D{std::round(area.w * 0.62), std::round(area.h * 0.66)};
        const auto hints = window->backend().geometryHints(Desktop::View::eBackendState::BACKEND_STATE_CURRENT);
        if (hints.minSize)
            size = Vector2D{std::max(size.x, hints.minSize->x), std::max(size.y, hints.minSize->y)};
        return Vector2D{std::min(size.x, area.w), std::min(size.y, area.h)};
    }

    void setFloating(const PHLWINDOW& window, bool floating) {
        const auto result = Config::Actions::floatWindow(floating ? Config::Actions::TOGGLE_ACTION_ENABLE : Config::Actions::TOGGLE_ACTION_DISABLE, window);
        if (!result)
            s_stats.last += " (float: " + result.error().message + ")";
    }

    void floatAt(const PHLWINDOW& window, const Vector2D& size) {
        // Hyprland floats a target at the size it last floated at, round the
        // middle of its tile
        window->windowTarget()->rememberFloatingSize(size);
        setFloating(window, true);
    }

    void finishProbe(const PHLWINDOWREF& ref, std::optional<Vector2D> natural) {
        const auto window = ref.lock();
        if (!window || !window->mapped() || !window->windowTarget() || window->windowTarget()->floating())
            return;
        if (natural && natural->x > 0 && natural->y > 0)
            s_naturalSize[window->metadata().appID()] = *natural;
        floatAt(window, floatingSize(window, natural));
    }

    // The tile's size is all the app has been told. A configure without a size
    // lets it choose (xdg-shell); its answer is the size it floats at. Each app
    // is asked once a session.
    void probe(const PHLWINDOW& window) {
        ++s_stats.probes;
        auto  probe = makeUnique<SProbe>();
        auto* raw   = probe.get();
        raw->window = window;
        raw->commit = window->backend().m_events.commit.listen([raw](bool) {
            const auto window = raw->window.lock();
            if (raw->done || !window)
                return;
            const auto acked = window->backend().reportedSize();
            if (acked.x != 0 || acked.y != 0)
                return; // not its answer yet
            raw->done = true;
            const auto natural = window->backend().geometry().box.size();
            after(0ms, [ref = raw->window, natural] { finishProbe(ref, natural); });
        });
        s_probes.push_back(std::move(probe));

        after(PROBE_TIMEOUT, [raw] {
            auto it = std::ranges::find_if(s_probes, [&](const UP<SProbe>& p) { return p.get() == raw; });
            if (it == s_probes.end())
                return;
            if (!raw->done) {
                ++s_stats.probeTimeouts;
                finishProbe(raw->window, std::nullopt);
            }
            s_probes.erase(it);
        });

        window->backend().configure(CBox{{}, {0, 0}}, window->m_monitor.lock(), true);
    }

    void toggleMaximize(const PHLWINDOW& window) {
        ++s_stats.maximize;
        s_stats.last = "maximize " + describe(window);
        if (!window->windowTarget() || Genie::minimizedOrMinimizing(window))
            return;

        // Fullscreen or maximized (SUPER + F, SUPER + D): out of that first
        if (Fullscreen::controller()->isFullscreen(window)) {
            Fullscreen::controller()->setFullscreenMode(window, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
            return;
        }
        std::erase_if(s_floatedAt, [](const auto& entry) { return !entry.first.lock(); });
        const auto floatedAt = std::ranges::find_if(s_floatedAt, [&](const auto& entry) { return entry.first.lock() == window; });
        if (window->windowTarget()->floating()) {
            const auto size = window->windowTarget()->position().size();
            if (floatedAt != s_floatedAt.end())
                floatedAt->second = size;
            else
                s_floatedAt.emplace_back(PHLWINDOWREF{window}, size);
            setFloating(window, false);
            return;
        }
        if (std::ranges::any_of(s_probes, [&](const UP<SProbe>& p) { return !p->done && p->window.lock() == window; }))
            return;

        if (floatedAt != s_floatedAt.end()) {
            floatAt(window, floatingSize(window, floatedAt->second));
            return;
        }
        if (const auto known = s_naturalSize.find(window->metadata().appID()); known != s_naturalSize.end()) {
            floatAt(window, floatingSize(window, known->second));
            return;
        }
        if (window->backend().isX11()) {
            floatAt(window, floatingSize(window, std::nullopt));
            return;
        }
        probe(window);
    }

    // ---- requests ----------------------------------------------------------

    void onStateRequest(const PHLWINDOWREF& ref, const Desktop::View::SBackendStateRequest& request) {
        const auto window = ref.lock();
        if (!window || !window->mapped())
            return;
        const bool wantsMinimize = request.minimized.value_or(false);
        // Hyprland handles maximize itself unless the window suppresses it
        const bool wantsMaximize = request.maximized.has_value() && window->fullscreenPolicy().requestSuppression().maximize;
        if (!wantsMinimize && !wantsMaximize)
            return;
        if (!userAsked(window)) {
            ++s_stats.ignored;
            s_stats.last = std::format("ignored {} {} (no click or key in it)", wantsMinimize ? "minimize" : "maximize", describe(window));
            return;
        }
        // A button does one thing per click
        s_lastInput = {};
        after(0ms, [ref, wantsMinimize] {
            const auto window = ref.lock();
            if (!window || !window->mapped())
                return;
            if (wantsMinimize)
                minimize(window);
            else
                toggleMaximize(window);
        });
    }

    // Hyprland's wm_capabilities leave minimize out, and apps then hide their
    // minimize button. Sent again with it, before the first configure for a new
    // window; one already shown gets a configure to apply it.
    void advertiseMinimize(const PHLWINDOW& window) {
        if (window->backend().isX11())
            return;
        const auto surface = window->backend().surface();
        if (!surface || !surface->m_role || surface->m_role->role() != SURFACE_ROLE_XDG_SHELL)
            return;
        const auto xdg      = static_cast<CXDGSurfaceRole*>(surface->m_role.get())->m_xdgSurface.lock();
        const auto toplevel = xdg ? xdg->m_toplevel.lock() : nullptr;
        if (!toplevel)
            return;

        struct {
            CXDGToplevelResource* toplevel;
            wl_resource*          found = nullptr;
        } find{.toplevel = toplevel.get()};
        wl_client_for_each_resource(
            surface->client(),
            [](wl_resource* resource, void* data) -> wl_iterator_result {
                auto* f = static_cast<decltype(find)*>(data);
                if (std::strcmp(wl_resource_get_class(resource), "xdg_toplevel") != 0 || CXDGToplevelResource::fromResource(resource).get() != f->toplevel)
                    return WL_ITERATOR_CONTINUE;
                f->found = resource;
                return WL_ITERATOR_STOP;
            },
            &find);
        if (!find.found || wl_resource_get_version(find.found) < 5)
            return;

        wl_array capabilities;
        wl_array_init(&capabilities);
        for (const uint32_t capability : {XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN, XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE, XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE})
            *static_cast<uint32_t*>(wl_array_add(&capabilities, sizeof(uint32_t))) = capability;
        wl_resource_post_event(find.found, 3 /* xdg_toplevel.wm_capabilities */, &capabilities);
        wl_array_release(&capabilities);
        // The whole configure, with the size and states it has: after one of the surface alone an
        // app takes itself for floating, and draws the shadow around its content into the tile
        if (!xdg->m_initialCommit)
            window->backend().configure(CBox{{}, window->backend().reportedSize()}, window->m_monitor.lock(), true);
    }

    void watch(const PHLWINDOW& window) {
        std::erase_if(s_watched, [](const SWatched& w) { return !w.window.lock(); });
        if (!window || std::ranges::any_of(s_watched, [&](const SWatched& w) { return w.window.lock() == window; }))
            return;
        PHLWINDOWREF ref{window};
        s_watched.push_back({.window = ref, .stateRequest = window->backend().m_events.stateRequest.listen([ref](const auto& request) { onStateRequest(ref, request); })});
        advertiseMinimize(window);
    }

} // namespace

void init() {
    auto& listeners = g_pGlobalState->listeners;
    listeners.push_back(Event::bus()->m_events.window.create.listen([](PHLWINDOW window) { watch(window); }));
    listeners.push_back(Event::bus()->m_events.window.destroy.listen([](PHLWINDOWREF window) {
        std::erase_if(s_watched, [&](const SWatched& w) { return !w.window.lock() || w.window == window; });
    }));

    // Who the user last clicked or typed into
    listeners.push_back(Event::bus()->m_events.input.mouse.button.listen([](IPointer::SButtonEvent, Event::SCallbackInfo&) { noteInput(windowUnderPointer()); }));
    listeners.push_back(Event::bus()->m_events.input.keyboard.key.listen([](IKeyboard::SKeyEvent event, Event::SCallbackInfo&) {
        if (event.state == WL_KEYBOARD_KEY_STATE_PRESSED)
            noteInput(Desktop::focusState()->window());
    }));
    // a tap focuses the window it lands on
    listeners.push_back(Event::bus()->m_events.input.touch.up.listen([](ITouch::SUpEvent, Event::SCallbackInfo&) { noteInput(Desktop::focusState()->window()); }));

    for (const auto& window : Desktop::viewState()->windows())
        watch(window);
}

void shutdown() {
    for (const auto& timer : s_timers)
        g_pEventLoopManager->removeTimer(timer);
    s_timers.clear();
    s_probes.clear();
    s_watched.clear();
    s_naturalSize.clear();
    s_floatedAt.clear();
    s_lastInput = {};
}

std::optional<std::string> handleHyprctl(std::string_view request, bool json) {
    if (request != "buttons")
        return std::nullopt;
    if (json)
        return std::format(R"({{"minimize": {}, "maximize": {}, "ignored": {}, "probes": {}, "probeTimeouts": {}, "fallbacks": {}, "watched": {}}})"
                           "\n",
                           s_stats.minimize, s_stats.maximize, s_stats.ignored, s_stats.probes, s_stats.probeTimeouts, s_stats.fallbacks, s_watched.size());
    std::string sizes;
    for (const auto& [app, size] : s_naturalSize)
        sizes += std::format("  {} {}x{}\n", app, (int)size.x, (int)size.y);
    return std::format("minimize {} maximize {} ignored {} probes {} (timed out {}) fallbacks {} watched {}\nlast: {}\n{}", s_stats.minimize, s_stats.maximize,
                       s_stats.ignored, s_stats.probes, s_stats.probeTimeouts, s_stats.fallbacks, s_watched.size(), s_stats.last, sizes);
}

} // namespace WindowButtons
