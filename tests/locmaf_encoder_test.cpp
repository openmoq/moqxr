#include "openmoq/publisher/locmaf_encoder.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
using namespace openmoq::publisher;
namespace fs = std::filesystem;
static std::vector<uint8_t> read(const fs::path &p) {
  std::ifstream f(p, std::ios::binary);
  if (!f)
    throw std::runtime_error(p.string());
  return {std::istreambuf_iterator<char>(f), {}};
}
static void check(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
static size_t find_type(const std::vector<uint8_t> &b,
                        const std::string &type) {
  auto it = std::search(b.begin(), b.end(), type.begin(), type.end());
  if (it == b.end())
    throw std::runtime_error("box type not found");
  return size_t(it - b.begin());
}
static void put32(std::vector<uint8_t> &b, size_t p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i)
    b.at(p + i) = uint8_t(v >> (24 - i * 8));
}
static uint32_t get32(const std::vector<uint8_t> &b, size_t p) {
  uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i)
    value = (value << 8) | b.at(p + i);
  return value;
}
// Reads one MOQT vi64 (the encoder's variable-length integer).
static uint64_t vi64(const std::vector<uint8_t> &b, size_t &p) {
  const uint8_t first = b.at(p++);
  unsigned extra = 0;
  while (extra < 8 && (first & (0x80u >> extra)))
    ++extra;
  uint64_t value = extra == 8 ? 0 : first & (0xffu >> (extra + 1));
  for (unsigned i = 0; i < extra; ++i)
    value = (value << 8) | b.at(p++);
  return value;
}
struct Header {
  uint64_t type = 0;
  std::vector<std::pair<uint64_t, uint64_t>> scalars; // even IDs only
  std::vector<uint64_t> ids;
};
// Skips genBoxes and returns the locmafHeader's field IDs and scalar values.
static Header header(const std::vector<uint8_t> &object) {
  size_t p = 0;
  Header h;
  while ((h.type = vi64(object, p)) == 1)
    p += vi64(object, p);
  if (h.type != 2 && h.type != 3)
    throw std::runtime_error("object has no locmafHeader");
  const auto end = vi64(object, p) + p;
  while (p < end) {
    const auto id = vi64(object, p);
    h.ids.push_back(id);
    if (id & 1)
      p += vi64(object, p);
    else
      h.scalars.emplace_back(id, vi64(object, p));
  }
  return h;
}
static bool has_id(const Header &h, uint64_t id) {
  return std::find(h.ids.begin(), h.ids.end(), id) != h.ids.end();
}
static uint64_t scalar(const Header &h, uint64_t id) {
  for (const auto &[key, value] : h.scalars)
    if (key == id)
      return value;
  throw std::runtime_error("scalar field missing");
}
// Runs a golden corpus through one encoder per case, in object order.
static void golden(const fs::path &root, LocmafVersion version) {
  for (auto &dir : fs::directory_iterator(root)) {
    if (!dir.is_directory())
      continue;
    std::vector<fs::path> objects;
    for (auto &file : fs::directory_iterator(dir.path() / "objects"))
      objects.push_back(file.path());
    std::sort(objects.begin(), objects.end());
    if (objects.empty())
      throw std::runtime_error(dir.path().string() + " has no objects");
    LocmafEncoder encoder(read(dir.path() / "init.mp4"), version);
    for (const auto &object : objects) {
      const auto stem = object.stem().string(); // gNNN_oNNN
      const auto group = std::stoull(stem.substr(1, 3));
      const auto id = std::stoull(stem.substr(6, 3));
      const auto actual = encoder.encode(
          read(dir.path() / "canonical" / (stem + ".cmfc")), group, id);
      if (actual != read(object))
        throw std::runtime_error(dir.path().filename().string() + "/" + stem +
                                 " golden mismatch");
    }
  }
}
template <class Exception = std::runtime_error, class F>
static void rejects(F f, const char *message) {
  try {
    f();
  } catch (const Exception &) {
    return;
  }
  throw std::runtime_error(message);
}
int main() {
  try {
#ifdef LOCMAF_FIXTURE_DIR
    const fs::path root = LOCMAF_FIXTURE_DIR;
#else
    const fs::path root = "tests/fixtures/locmaf";
#endif
#ifdef LOCMAF_04_FIXTURE_DIR
    const fs::path root04 = LOCMAF_04_FIXTURE_DIR;
#else
    const fs::path root04 = "tests/fixtures/locmaf-0.4";
#endif
    golden(root, LocmafVersion::k03);
    golden(root04, LocmafVersion::k04);
    {
      // 0.4 carries the mfhd sequence number: absolute in a full header
      // (ID 18), as a change of step in a delta header (ID 20). 0.3 does not.
      const auto dir = root04 / "seqnum-increment";
      const auto init04 = read(dir / "init.mp4");
      const auto c0 = read(dir / "canonical/g000_o000.cmfc");
      const auto c1 = read(dir / "canonical/g000_o001.cmfc");
      const auto c2 = read(dir / "canonical/g000_o002.cmfc");
      const auto seq = get32(c0, find_type(c0, "mfhd") + 8);
      check(seq != 0 && get32(c1, find_type(c1, "mfhd") + 8) == seq + 1,
            "fixture must increment a nonzero sequence number");
      LocmafEncoder v04(init04, LocmafVersion::k04);
      const auto full = header(v04.encode(c0, 0, 0));
      check(full.type == 2 && scalar(full, 18) == seq && !has_id(full, 20),
            "0.4 full header must carry ID 18 only");
      const auto first = header(v04.encode(c1, 0, 1));
      check(first.type == 3 && scalar(first, 20) == 2 && !has_id(first, 18),
            "0.4 delta must carry the +1 step as zigzag 2 in ID 20");
      check(!has_id(header(v04.encode(c2, 0, 2)), 20),
            "an unchanged step must not be resent");
      LocmafEncoder v03(init04);
      check(!has_id(header(v03.encode(c0, 0, 0)), 18) &&
                !has_id(header(v03.encode(c1, 0, 1)), 20),
            "0.3 must not carry sequence-number fields");
      // A zero sequence number needs no ID 18.
      auto zero = c0;
      put32(zero, find_type(zero, "mfhd") + 8, 0);
      LocmafEncoder v04_zero(init04, LocmafVersion::k04);
      check(!has_id(header(v04_zero.encode(zero, 0, 0)), 18),
            "sequence number 0 must not be emitted");
      // A wrap from 0xFFFFFFFF to 0 is a step of +1, then -1 back to 0.
      auto high = c0, low = c1, same = c2;
      put32(high, find_type(high, "mfhd") + 8, 0xffffffff);
      put32(low, find_type(low, "mfhd") + 8, 0);
      put32(same, find_type(same, "mfhd") + 8, 0);
      LocmafEncoder v04_wrap(init04, LocmafVersion::k04);
      v04_wrap.encode(high, 0, 0);
      check(scalar(header(v04_wrap.encode(low, 0, 1)), 20) == 2,
            "a wrap must be a +1 step");
      check(scalar(header(v04_wrap.encode(same, 0, 2)), 20) == 1,
            "returning to step 0 must send ID 20 as zigzag -1");
    }
    {
      // LOCMAF-02 section 8.4: a box after a segment's last mdat arrives
      // ahead of the next styp and is not carried as a genBox.
      const auto dir = root / "single-sample";
      const auto init03 = read(dir / "init.mp4");
      const auto base = read(dir / "canonical/g000_o000.cmfc");
      const std::vector<uint8_t> styp = {0,   0,   0,   16,  's', 't', 'y', 'p',
                                         'c', 'm', 'f', '2', 0,   0,   0,   0};
      const std::vector<uint8_t> trailing = {0, 0, 0, 9, 'f', 'r', 'e', 'e', 7};
      auto with_styp = styp;
      with_styp.insert(with_styp.end(), base.begin(), base.end());
      auto with_trailing = trailing;
      with_trailing.insert(with_trailing.end(), with_styp.begin(),
                           with_styp.end());
      LocmafEncoder a(init03, LocmafVersion::k04), b(init03, LocmafVersion::k04);
      check(a.encode(with_trailing, 0, 0) == b.encode(with_styp, 0, 0),
            "0.4 must drop a box ahead of the segment's styp");
      LocmafEncoder c(init03), d(init03);
      check(c.encode(with_trailing, 0, 0) != d.encode(with_styp, 0, 0),
            "0.3 keeps every box ahead of the moof");
      // A box between a styp and the moof belongs to the chunk.
      auto inside = styp;
      inside.insert(inside.end(), trailing.begin(), trailing.end());
      inside.insert(inside.end(), base.begin(), base.end());
      LocmafEncoder e(init03, LocmafVersion::k04);
      check(e.encode(inside, 0, 0).size() ==
                b.encode(with_styp, 1, 0).size() + 1 + 1 + 5,
            "0.4 keeps a box between styp and moof");
      // The drop also applies when the chunk falls back to rawBoxes, here
      // because a box follows the mdat.
      const std::vector<uint8_t> after = {0, 0, 0, 8, 'f', 'r', 'e', 'e'};
      auto raw_trailing = with_trailing;
      raw_trailing.insert(raw_trailing.end(), after.begin(), after.end());
      auto raw_expected = with_styp;
      raw_expected.insert(raw_expected.end(), after.begin(), after.end());
      raw_expected.insert(raw_expected.begin(), 4);
      LocmafEncoder f(init03, LocmafVersion::k04);
      check(f.encode(raw_trailing, 0, 0) == raw_expected,
            "0.4 rawBoxes must not carry a box ahead of the segment's styp");
      auto raw03 = raw_trailing;
      raw03.insert(raw03.begin(), 4);
      LocmafEncoder g(init03);
      check(g.encode(raw_trailing, 0, 0) == raw03,
            "0.3 rawBoxes carries the whole chunk");
    }
    const auto init = read(root / "single-sample/init.mp4");
    const auto chunk = read(root / "single-sample/canonical/g000_o000.cmfc");
    const auto next = read(root / "single-sample/canonical/g000_o001.cmfc");
    LocmafEncoder encoder(init);
    const auto full = encoder.encode(chunk, 7, 10);
    check(full.front() == 2, "first nonzero object must be full");
    check(encoder.encode(next, 7, 11).front() == 3,
          "contiguous chunk must use delta");
    check(encoder.encode(next, 8, 12).front() == 2, "new group must use full");
    encoder.reset();
    encoder.encode(chunk, 7, 10);
    check(encoder.encode(next, 7, 12).front() == 2, "object gap must reanchor");
    encoder.reset();
    encoder.encode(chunk, 7, 10);
    check(encoder.encode(next, 7, 11, true).front() == 2,
          "forced full must reanchor");
    encoder.reset();
    check(encoder.encode(chunk, 7, 10) == full, "reset must reproduce full");
    // Explicit per-sample duration must normalize exactly like the trex
    // default.
    auto explicit_duration = chunk;
    const auto tr = find_type(explicit_duration, "trun");
    check((get32(explicit_duration, tr + 4) & 0x100) == 0,
          "fixture must inherit duration");
    const auto old_tr_size = get32(explicit_duration, tr - 4);
    const auto moof = find_type(explicit_duration, "moof");
    const auto traf = find_type(explicit_duration, "traf");
    for (auto start : {moof - 4, traf - 4, tr - 4})
      put32(explicit_duration, start, get32(explicit_duration, start) + 4);
    put32(explicit_duration, tr + 4, get32(explicit_duration, tr + 4) | 0x100);
    put32(explicit_duration, tr + 12, get32(explicit_duration, tr + 12) + 4);
    explicit_duration.insert(explicit_duration.begin() + tr - 4 + old_tr_size,
                             {0, 0, 0x0b, 0xb8});
    encoder.reset();
    check(encoder.encode(explicit_duration, 7, 10) == full,
          "equivalent duration placement must normalize");
    auto raw = chunk;
    raw.insert(raw.end(), {0, 0, 0, 8, 'f', 'r', 'e', 'e'});
    auto expected_raw = raw;
    expected_raw.insert(expected_raw.begin(), 4);
    check(encoder.encode(raw, 7, 11) == expected_raw,
          "rawBoxes must preserve input");
    check(encoder.encode(next, 7, 12).front() == 2,
          "rawBoxes must reset chain");
    for (const std::string type : {"pssh", "sgpd", "sbgp", "subs"}) {
      auto excluded = chunk;
      excluded.insert(excluded.end(), {0, 0, 0, 8});
      excluded.insert(excluded.end(), type.begin(), type.end());
      rejects<LocmafIneligible>([&] { encoder.encode(excluded, 7, 13); },
                                "excluded box must reject track");
    }
    auto malformed = chunk;
    put32(malformed, 0, 1);
    rejects([&] { encoder.encode(malformed, 7, 13); },
            "largesize escape must reject");
    malformed = chunk;
    malformed.pop_back();
    rejects([&] { encoder.encode(malformed, 7, 13); },
            "truncated box must reject");
    malformed = chunk;
    put32(malformed, find_type(malformed, "trun") + 8, 0xffffffff);
    rejects([&] { encoder.encode(malformed, 7, 13); },
            "unbounded count must reject");
    rejects([&] { LocmafEncoder empty({}); }, "empty init must reject");
    // External auxiliary information must not disappear on constant-IV tracks.
    auto external = read(root / "cbcs-omit/canonical/g000_o000.cmfc");
    const auto external_moof = find_type(external, "moof");
    const auto external_traf = find_type(external, "traf");
    const auto external_trun = find_type(external, "trun");
    const auto insertion =
        external_moof - 4 + get32(external, external_moof - 4);
    const std::vector<uint8_t> saiz = {0, 0, 0, 17, 's', 'a', 'i', 'z', 0,
                                       0, 0, 0, 2,  0,   0,   0,   2};
    for (auto start : {external_moof - 4, external_traf - 4})
      put32(external, start, get32(external, start) + saiz.size());
    put32(external, external_trun + 12,
          get32(external, external_trun + 12) + saiz.size());
    external.insert(external.begin() + insertion, saiz.begin(), saiz.end());
    LocmafEncoder protected_encoder(read(root / "cbcs-omit/init.mp4"));
    check(protected_encoder.encode(external, 0, 0).front() == 4,
          "external auxiliary information must remain raw");
    // A missing tfdt is legal raw carriage outside the compact field model.
    auto no_tfdt = chunk;
    const auto tfdt_type = find_type(no_tfdt, "tfdt");
    std::copy_n("free", 4, no_tfdt.begin() + tfdt_type);
    check(encoder.encode(no_tfdt, 9, 0).front() == 4,
          "missing tfdt must fall back to raw");
    auto final_moof = chunk;
    final_moof.resize(find_type(final_moof, "mdat") - 4);
    check(encoder.encode(final_moof, 9, 0).front() == 4,
          "final moof must fall back safely");
    std::vector<uint8_t> deep = {0, 0, 0, 8, 'f', 'r', 'e', 'e'};
    for (unsigned i = 0; i < 256; ++i) {
      deep.insert(deep.begin(), {0, 0, 0, 0, 'm', 'o', 'o', 'f'});
      put32(deep, 0, deep.size());
    }
    rejects([&] { encoder.encode(deep, 9, 0); },
            "excessive nesting must reject");
    // Absolute tfdt values must retain all 64 bits, including vi64's ninth
    // byte.
    auto wide = chunk;
    const auto td = find_type(wide, "tfdt");
    check(wide.at(td + 4) == 1, "fixture tfdt must be version 1");
    std::fill(wide.begin() + td + 8, wide.begin() + td + 16, 0xff);
    const auto encoded = encoder.encode(wide, 9, 0);
    const std::vector<uint8_t> wide_field = {10,  255, 255, 255, 255,
                                             255, 255, 255, 255, 255};
    check(std::search(encoded.begin(), encoded.end(), wide_field.begin(),
                      wide_field.end()) != encoded.end(),
          "64-bit BMDT must use nine-byte vi64");
    std::cout << "LOCMAF golden vectors and boundary cases passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
