// SHA-256 (FIPS 180-4), portable C++: the same digest on every host, with no OS crypto API.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace radical {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t size);
    void finish(uint8_t out[32]);

private:
    void block(const uint8_t* p);
    uint32_t h_[8];
    uint8_t buf_[64];
    size_t used_ = 0;
    uint64_t bytes_ = 0;
};

void sha256(const void* data, size_t size, uint8_t out[32]);
std::string hex(const uint8_t* bytes, size_t n);

}  // namespace radical
