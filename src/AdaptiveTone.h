#pragma once
#include <string>

namespace AdaptiveTone {
void Configure(bool enabled, int strength);
void Reconnect();
std::wstring Status();

// Called only on the existing sensor thread.
void Poll(bool studioReady, bool hdr);
void Shutdown(bool hdr);
}
