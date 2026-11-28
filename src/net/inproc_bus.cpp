#include "stratum-local/inproc_bus.h"

#include <kj/debug.h>

#include <deque>
#include <unordered_map>

namespace stratum_local {

namespace {

class InProcessReceiver;

struct BusRegistry {
    std::unordered_map<std::string, InProcessReceiver*> listeners;
};

BusRegistry& registry() {
    static BusRegistry reg;
    return reg;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
class InProcessReceiver final : public kj::ConnectionReceiver {
public:
    explicit InProcessReceiver(std::string name) : m_name(std::move(name)) {
        auto& map = registry().listeners;
        if (map.find(m_name) != map.end()) {
            KJ_FAIL_REQUIRE("inproc endpoint already listening", m_name);
        }
        map[m_name] = this;
    }

    ~InProcessReceiver() noexcept {
        auto& map = registry().listeners;
        auto it = map.find(m_name);
        if (it != map.end() && it->second == this) {
            map.erase(it);
        }
        while (!m_waiters.empty()) {
            auto waiter = kj::mv(m_waiters.front());
            m_waiters.pop_front();
            waiter->reject(KJ_EXCEPTION(DISCONNECTED, "inproc listener closed: " + m_name));
        }
        m_pending.clear();
    }

    kj::Promise<kj::Own<kj::AsyncIoStream>> accept() override {
        if (!m_pending.empty()) {
            auto stream = kj::mv(m_pending.front());
            m_pending.pop_front();
            return kj::mv(stream);
        }
        auto paf = kj::newPromiseAndFulfiller<kj::Own<kj::AsyncIoStream>>();
        m_waiters.push_back(kj::mv(paf.fulfiller));
        return kj::mv(paf.promise);
    }

    kj::uint getPort() override {
        return 0;
    }

    void deliver(kj::Own<kj::AsyncIoStream> server_end) {
        while (!m_waiters.empty()) {
            auto waiter = kj::mv(m_waiters.front());
            m_waiters.pop_front();
            if (waiter->isWaiting()) {
                waiter->fulfill(kj::mv(server_end));
                return;
            }
        }
        m_pending.push_back(kj::mv(server_end));
    }

private:
    std::string m_name;
    std::deque<kj::Own<kj::AsyncIoStream>> m_pending;
    std::deque<kj::Own<kj::PromiseFulfiller<kj::Own<kj::AsyncIoStream>>>> m_waiters;
};
#pragma GCC diagnostic pop

} // anonymous namespace

InProcessBus& InProcessBus::instance() {
    static InProcessBus bus;
    return bus;
}

kj::Own<kj::ConnectionReceiver> InProcessBus::listen(const std::string& name) {
    return kj::heap<InProcessReceiver>(name);
}

kj::Promise<kj::Own<kj::AsyncIoStream>> InProcessBus::connect(const std::string& name) {
    auto& map = registry().listeners;
    auto it = map.find(name);
    if (it == map.end() || it->second == nullptr) {
        return KJ_EXCEPTION(DISCONNECTED, "inproc endpoint not listening: " + name);
    }
    auto pipe = kj::newTwoWayPipe();
    it->second->deliver(kj::mv(pipe.ends[0]));
    return kj::mv(pipe.ends[1]);
}

bool InProcessBus::hasListener(const std::string& name) const {
    auto& map = registry().listeners;
    return map.find(name) != map.end();
}

} // namespace stratum_local
