#pragma once

#include <kj/async-io.h>

#include <string>

namespace stratum_local {

/**
 * Process-local in-memory transport registry backed by kj::newTwoWayPipe().
 *
 * Allows collocated Stratum Local components inside `sld` to connect over
 * `inproc://<name>` endpoints with zero sockets, ports, or kernel syscalls
 * while preserving the exact kj::AsyncIoStream / kj::ConnectionReceiver
 * interfaces used for TCP and Unix domain sockets.
 *
 * All listeners and connectors using an InProcessBus must run on the same
 * KJ event loop thread.
 */
class InProcessBus {
public:
    static InProcessBus& instance();

    // Register a listener under `name` and return a kj::ConnectionReceiver
    // whose accept() yields incoming kj::newTwoWayPipe() server ends.
    // Throws kj::Exception if `name` is already bound.
    kj::Own<kj::ConnectionReceiver> listen(const std::string& name);

    // Connect to an active listener registered under `name`.
    // Returns a kj::TwoWayPipe client end, or a rejected promise if not bound.
    kj::Promise<kj::Own<kj::AsyncIoStream>> connect(const std::string& name);

    // Returns true if a listener is currently registered for `name`.
    bool hasListener(const std::string& name) const;
};

} // namespace stratum_local
