#ifndef QUASAR_AEAD_H
#define QUASAR_AEAD_H

#include <cstddef>
#include <cstdint>
#include <vector>

// RFC 8439 Poly1305 one-time authenticator.
class Poly1305 {
public:
    explicit Poly1305(const uint8_t key[32]);
    void update(const uint8_t* data, size_t len);
    void finish(uint8_t tag[16]);

private:
    void blocks(const uint8_t* m, size_t len, uint32_t hibit);
    uint32_t r[5], h[5], pad[4];
    uint8_t buf[16];
    size_t buf_len = 0;
};

constexpr size_t AEAD_TAG_SIZE = 16;

// RFC 8439 ChaCha20-Poly1305. Encrypts `data` in place and returns the 16-byte tag.
// `aad` is authenticated but not encrypted (Quasar uses the wire header here).
void aead_encrypt(std::vector<uint8_t>& data, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t* aad, size_t aad_len, uint8_t tag[16]);

// Verifies the tag in constant time, then decrypts `data` in place.
// Returns false (and leaves `data` untouched) if authentication fails.
bool aead_decrypt(std::vector<uint8_t>& data, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t* aad, size_t aad_len, const uint8_t tag[16]);

// Fills `buf` from the operating system CSPRNG. Throws std::runtime_error on failure.
void secure_random(uint8_t* buf, size_t len);

#endif // QUASAR_AEAD_H
