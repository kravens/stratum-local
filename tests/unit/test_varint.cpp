#include "test_helpers.h"
#include "stratum-local/common.h"

#include <cassert>
#include <iostream>
#include <vector>

void test_target_boundary_checks() {
    std::cout << "[RUN] test_target_boundary_checks..." << std::endl;

    std::array<uint8_t, 32> target = {0};
    // Set target to high difficulty: byte 31 is 0x00, byte 30 is 0x00, byte 29 is 0x01
    target[29] = 0x01;

    std::array<uint8_t, 32> winning_hash = {0};
    winning_hash[29] = 0x00; // strictly less than target

    std::array<uint8_t, 32> equal_hash = target; // equal

    std::array<uint8_t, 32> losing_hash = {0};
    losing_hash[29] = 0x02; // strictly greater than target

    assert(stratum_local::check_target(winning_hash, target));
    assert(stratum_local::check_target(equal_hash, target));
    assert(!stratum_local::check_target(losing_hash, target));

    std::cout << "  -> PoW target boundary comparison tests passed!" << std::endl;
}

void test_bip34_height_encoding() {
    std::cout << "[RUN] test_bip34_height_encoding..." << std::endl;

    // Height 0 -> OP_0 (0x00)
    auto h0 = stratum_local::encode_bip34_height(0);
    assert(h0.size() == 1 && h0[0] == 0x00);

    // Height 1 -> OP_1 (0x51), Height 16 -> OP_16 (0x60)
    auto h1 = stratum_local::encode_bip34_height(1);
    assert(h1.size() == 1 && h1[0] == 0x51);
    auto h16 = stratum_local::encode_bip34_height(16);
    assert(h16.size() == 1 && h16[0] == 0x60);

    // Height 17 -> 0x01 0x11
    auto h17 = stratum_local::encode_bip34_height(17);
    assert(h17.size() == 2 && h17[0] == 0x01 && h17[1] == 0x11);

    // Height 800000 (0x0c3500)
    auto h800k = stratum_local::encode_bip34_height(800000);
    assert(h800k[0] == 3);
    assert(h800k[1] == 0x00);
    assert(h800k[2] == 0x35);
    assert(h800k[3] == 0x0c);

    std::cout << "  -> BIP 34 height serialization tests passed!" << std::endl;
}

int main() {
    test_target_boundary_checks();
    test_bip34_height_encoding();

    std::cout << "[SUCCESS] test_varint completed successfully." << std::endl;
    return 0;
}
