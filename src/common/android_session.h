// Licensed under GPLv2 or any later version
#pragma once

#include <mutex>

namespace AndroidSession {
// Supplied by the Android frontend. The launch ticket remains active until
// shutdown, even if the renderer is temporarily detached during a restore.
bool Stopped();
bool PresentationInterrupted();
void RequestSettingsUpdate(bool layout = false);
void ReloadSettings();
// The presentation thread can outlive a decoder idle point during a reload.
inline std::mutex config_mutex;
bool BeginSecondaryCreation();
void EndSecondaryCreation();
} // namespace AndroidSession
