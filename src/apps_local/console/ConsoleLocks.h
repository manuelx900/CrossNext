#pragma once

// Creates the locks the stdio console allocates on first use -- at boot, while
// internal memory is plentiful.
//
// CrossNext logs through `Serial`, so in a normal session nothing goes through
// newlib until an ESP-IDF component's first ESP_LOGE(): on the X4 Pro that was
// mDNS, with the web interface up and internal RAM as full as it gets. Each
// lock on that path is created lazily, and a lock that cannot be created is an
// abort() rather than a lost log line. ConsoleLocks.cpp has the crash report.
//
// One call, first thing in setup(). On the simulator it does nothing.

namespace consolelocks {

void init();

}  // namespace consolelocks
