// Every copy kernel against a byte-by-byte reference, including the wrap at the end of the ring.
#include <cstring>
#include <vector>

#include "check.h"
#include "core/frame_copy.h"

using namespace hyperasio;

int main() {
    constexpr std::uint32_t kRing = 37;
    for (std::uint32_t bytes : {2u, 3u, 4u})
        for (std::uint32_t channels : {1u, 2u, 4u, 6u, 8u, 64u})
            for (std::uint32_t n : {1u, 2u, 7u, 16u})
                for (std::uint32_t skip : {0u, 1u})  // skip: leave every second channel inactive
                    for (std::uint32_t at : {0u, 5u, kRing - 1}) {
                        const std::uint32_t frameBytes = bytes * channels;
                        alignas(64) std::byte ring[kRing * 256];
                        for (std::size_t i = 0; i < sizeof ring; ++i) ring[i] = static_cast<std::byte>(i * 7 + 3);
                        std::vector<ChannelSlot> slots;
                        std::vector<std::vector<std::byte>> mem;
                        for (std::uint32_t c = 0; c < channels; c += 1 + skip) {
                            mem.emplace_back(2 * n * bytes);
                            ChannelSlot s;
                            s.byteOffset = c * bytes;
                            s.half[0] = mem.back().data();
                            s.half[1] = mem.back().data() + n * bytes;
                            slots.push_back(s);
                        }
                        const CopyPlan plan{slots.data(), static_cast<std::uint32_t>(slots.size()), ring, kRing, frameBytes, n};
                        for (unsigned half : {0u, 1u}) {
                            selectPull(bytes, n)(plan, at, half);
                            for (const ChannelSlot& s : slots)
                                for (std::uint32_t i = 0; i < n; ++i)
                                    CHECK(!std::memcmp(s.half[half] + i * bytes, ring + ((at + i) % kRing) * frameBytes + s.byteOffset, bytes));
                        }
                        for (std::size_t k = 0; k < mem.size(); ++k)
                            for (std::size_t i = 0; i < mem[k].size(); ++i) mem[k][i] = static_cast<std::byte>(k * 31 + i * 5 + 1);
                        for (unsigned half : {0u, 1u}) {
                            std::byte before[sizeof ring];
                            std::memcpy(before, ring, sizeof ring);
                            selectPush(bytes, n, frameBytes)(plan, at, half);
                            for (std::uint32_t f = 0; f < kRing; ++f) {
                                const std::uint32_t i = (f + kRing - at) % kRing;
                                if (i >= n) {
                                    CHECK(!std::memcmp(ring + f * frameBytes, before + f * frameBytes, frameBytes));
                                    continue;
                                }
                                for (const ChannelSlot& s : slots)
                                    CHECK(!std::memcmp(ring + f * frameBytes + s.byteOffset, s.half[half] + i * bytes, bytes));
                            }
                        }
                    }
    return testResult("frame_copy_test");
}
