#pragma once

#include <optional>
#include <string>
#include <string_view>

// An app's own minimize and maximize buttons (and a double-click on its title
// bar).
//
// Hyprland drops an app's minimize request. It turns a maximize request into
// its maximized mode, unless the window has `suppress_event = "maximize"`. The
// rice sets that on every window, because apps also ask at startup to restore a
// saved state, and that would break tiling. Here a request that follows a click
// or a key press in that same window is taken as the user's:
//
//   minimize   the window pours into its dock icon, as SUPER + H does (the
//              shell is told through the `minimized` event, which carries the
//              icon; without the shell it pours to the bottom of the screen)
//   maximize   tiled <-> floating, as SUPER + ALT + Space does. Floating, it
//              takes the size the app picks for itself, not the size of its tile.
//
// Hyprland also tells apps it can't minimize, so it advertises that it can.
namespace WindowButtons {

void init();
void shutdown();

// `hyprctl hyprglass buttons`: what came in and what was done with it.
[[nodiscard]] std::optional<std::string> handleHyprctl(std::string_view request, bool json);

} // namespace WindowButtons
