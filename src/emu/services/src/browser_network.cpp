// SPDX-License-Identifier: GPL-3.0-or-later
#include <services/bluetooth/btmidman.h>
#include <services/bluetooth/protocols/overall.h>
#include <services/internet/protocols/overall.h>

namespace eka2l1::epoc::bt {
    midman::midman()
        : local_name_(u"eka2l1")
        , native_handle_(nullptr) {
    }

    class offline_midman final : public midman {
        midman_type type() const override {
            return MIDMAN_PHYSICAL_BT;
        }
    };

    std::unique_ptr<midman> make_bluetooth_midman(const config::state &, std::uint32_t) {
        return std::make_unique<offline_midman>();
    }

    void add_bluetooth_stack_protocols(socket_server *, midman *, bool) {}
}

namespace eka2l1::epoc::internet {
    void add_internet_stack_protocols(socket_server *, bool) {}
}
