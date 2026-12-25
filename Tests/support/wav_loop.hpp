#ifndef YSE_TESTS_SUPPORT_WAV_LOOP_HPP
#define YSE_TESTS_SUPPORT_WAV_LOOP_HPP

// Marks a loop in a WAV file (issue #1522). The `smpl` chunk is written by hand,
// so that a test sees what an audio editor stores, not what libsndfile makes of it.

#include <cstdint>
#include <fstream>
#include <ios>
#include <string>

namespace TestHelpers {

  // Appends a loop of the frames start..end, both part of it. `type` is that of
  // the chunk: 0 forward, 1 back and forth, 2 backward.
  inline bool markWavLoop(const std::string& path, std::uint32_t start, std::uint32_t end,
                          std::uint32_t type = 0) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    auto word = [&](std::uint32_t v) {
      for (int shift = 0; shift < 32; shift += 8)
        f.put(static_cast<char>((v >> shift) & 0xffu));
    };
    f.seekp(0, std::ios::end);
    if (f.tellp() % 2 != 0) f.put('\0');
    f.write("smpl", 4);
    word(60); // the size of what follows
    for (std::uint32_t v : {0u, 0u, 0u, 60u, 0u, 0u, 0u, 1u, 0u}) // 60 the key, 1 loop
      word(v);
    for (std::uint32_t v : {0u, type, start, end, 0u, 0u})
      word(v);
    const auto size = static_cast<std::uint32_t>(f.tellp());
    f.seekp(4);
    word(size - 8); // the RIFF chunk
    f.close();
    return !f.fail();
  }

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_WAV_LOOP_HPP
