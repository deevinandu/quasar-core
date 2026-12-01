// RFC 8439 test vectors for Poly1305 (2.5.2) and ChaCha20-Poly1305 AEAD (2.8.2).
#include "aead.h"
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

static std::vector<uint8_t> hex(const std::string& s) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < s.size(); i += 2) out.push_back((uint8_t)std::stoi(s.substr(i, 2), nullptr, 16));
    return out;
}

static int failures = 0;
static void check(bool ok, const char* name) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
    if (!ok) failures++;
}

int main() {
    // RFC 8439 2.5.2
    {
        auto key = hex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b");
        std::string msg = "Cryptographic Forum Research Group";
        uint8_t tag[16];
        Poly1305 mac(key.data());
        mac.update((const uint8_t*)msg.data(), msg.size());
        mac.finish(tag);
        check(std::memcmp(tag, hex("a8061dc1305136c6c22b8baf0c0127a9").data(), 16) == 0, "Poly1305 RFC 8439 2.5.2");
    }

    // RFC 8439 2.8.2
    auto key = hex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    auto nonce = hex("070000004041424344454647");
    auto aad = hex("50515253c0c1c2c3c4c5c6c7");
    std::string pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    auto expected_ct = hex(
        "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
        "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
        "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
        "3ff4def08e4b7a9de576d26586cec64b6116");
    auto expected_tag = hex("1ae10b594f09e26a7e902ecbd0600691");

    std::vector<uint8_t> data(pt.begin(), pt.end());
    uint8_t tag[16];
    aead_encrypt(data, key.data(), nonce.data(), aad.data(), aad.size(), tag);
    check(data == expected_ct, "AEAD ciphertext RFC 8439 2.8.2");
    check(std::memcmp(tag, expected_tag.data(), 16) == 0, "AEAD tag RFC 8439 2.8.2");

    auto copy = data;
    check(aead_decrypt(copy, key.data(), nonce.data(), aad.data(), aad.size(), tag) &&
          std::string(copy.begin(), copy.end()) == pt, "AEAD round trip");

    copy = data; copy[5] ^= 0x01;
    check(!aead_decrypt(copy, key.data(), nonce.data(), aad.data(), aad.size(), tag), "Rejects tampered ciphertext");

    copy = data; auto bad_aad = aad; bad_aad[0] ^= 0x80;
    check(!aead_decrypt(copy, key.data(), nonce.data(), bad_aad.data(), bad_aad.size(), tag), "Rejects tampered AAD");

    uint8_t r1[32] = {0}, r2[32] = {0};
    secure_random(r1, 32); secure_random(r2, 32);
    check(std::memcmp(r1, r2, 32) != 0, "secure_random produces distinct output");

    std::cout << (failures ? "AEAD tests FAILED" : "AEAD tests SUCCESSFUL") << std::endl;
    return failures ? 1 : 0;
}
