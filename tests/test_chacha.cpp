// ChaCha20 against the RFC 8439 section 2.4.2 known-answer vector.
#include "chacha.h"
#include "test_util.h"

#include <string>
#include <vector>

static std::vector<uint8_t> hex(const std::string& s) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < s.size(); i += 2) out.push_back((uint8_t)std::stoi(s.substr(i, 2), nullptr, 16));
    return out;
}

int main() {
    uint8_t key[32];
    for (int i = 0; i < 32; ++i) key[i] = (uint8_t)i;
    const uint8_t nonce[12] = {0, 0, 0, 0, 0, 0, 0, 0x4a, 0, 0, 0, 0};
    std::string pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    auto expected = hex(
        "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
        "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
        "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
        "5af90bbf74a35be6b40b8eedf2785e42874d");

    std::vector<uint8_t> data(pt.begin(), pt.end());
    ChaCha20::process(data, key, nonce, 1);
    check(data == expected, "ChaCha20 RFC 8439 2.4.2 ciphertext");

    ChaCha20::process(data, key, nonce, 1);
    check(std::string(data.begin(), data.end()) == pt, "ChaCha20 decrypts back to plaintext");

    std::vector<uint8_t> empty;
    ChaCha20::process(empty, key, nonce, 1);
    check(empty.empty(), "empty input is a no-op");

    return qtest::finish("ChaCha20");
}
