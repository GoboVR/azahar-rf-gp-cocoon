// Licensed under GPLv2 or any later version
#pragma once

#include <atomic>
#include <memory>
#include <utility>

// Access under the frontend surface mutex. While loading or retiring a renderer,
// only the worker may touch the attached windows. The UI replaces the requested
// surfaces, never the references in use by the worker. No per-frame polling.
template <typename Window>
class LaunchSurfaces {
public:
    using Handle = std::shared_ptr<Window>;
    struct Snapshot {
        Handle main;
        Handle secondary;
        bool shown = true;
        bool main_changed{};
        bool secondary_changed{};
    };

    void Replace(bool secondary, Handle surface) {
        // Even the same ANativeWindow can have new dimensions.
        (secondary ? requested.secondary : requested.main) = std::move(surface);
        (secondary ? requested.secondary_changed : requested.main_changed) = true;
    }

    bool Show(bool shown) {
        return std::exchange(requested.shown, shown) != shown;
    }

    bool Ready(bool secondary) const {
        return bool(secondary ? requested.secondary : requested.main);
    }

    Snapshot Take() {
        Snapshot copy = requested;
        requested.main_changed = requested.secondary_changed = false;
        return copy;
    }

    // Initially detached. A failed or interrupted boot stays detached until
    // the next successful load, including while the old renderer shuts down.
    std::atomic_bool detached{true};

private:
    Snapshot requested;
};
