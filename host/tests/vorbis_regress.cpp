// Decoder regression replay (red team 2026-12-15): feeds each corpus file to stb_vorbis the way a
// Sinfónica follower does (core/src/group.cpp GroupClient::data_loop: open_pushdata on the leader's
// header, then decode_frame_pushdata over its frames). Build it 32-bit with AddressSanitizer
// (host/CMakeLists.txt, LISTENICA_VORBIS_REGRESS): the board is 32-bit, and the size overflows it
// guards against only wrap there. Any memory error aborts the run with an ASan report.
// Corpus files: [u16 LE header length][header bytes][frame bytes...]. Usage: vorbis_regress <dir>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

extern "C" {
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
}

static void replay(const std::vector<uint8_t>& f) {
  if (f.size() < 2) return;
  size_t hl = size_t(f[0]) | size_t(f[1]) << 8;
  const uint8_t* data = f.data() + 2;
  size_t size = f.size() - 2;
  if (hl > size) hl = size;
  int used = 0, err = 0;
  stb_vorbis* v = stb_vorbis_open_pushdata(data, int(hl), &used, &err, nullptr);
  if (!v) return;  // refused: fine, as long as nothing was corrupted on the way
  size_t pos = size_t(used);
  for (int guard = 0; pos < size && guard < 4096; guard++) {
    int ch = 0, samples = 0;
    float** out = nullptr;
    int u = stb_vorbis_decode_frame_pushdata(v, data + pos, int(size - pos), &ch, &out, &samples);
    if (u == 0) break;
    pos += size_t(u);
    volatile float s = 0;
    for (int c = 0; c < ch && c < 2; c++)
      for (int i = 0; i < samples; i++) s += out[c][i];
  }
  stb_vorbis_close(v);
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  int n = 0;
  for (const auto& e : std::filesystem::directory_iterator(argv[1])) {
    if (!e.is_regular_file()) continue;
    std::ifstream in(e.path(), std::ios::binary);
    std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    printf("replay %s (%zu bytes)\n", e.path().filename().string().c_str(), f.size());
    fflush(stdout);
    replay(f);
    n++;
  }
  printf("vorbis regression: %d inputs replayed without a memory error\n", n);
  return n ? 0 : 1;
}
