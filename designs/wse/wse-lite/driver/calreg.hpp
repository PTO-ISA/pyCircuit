#pragma once

#include "workload.hpp"
#include <iterator>
#include <map>

namespace fixture {
struct Window {
  unsigned source, ports, duration;
};
struct Image {
  Mask members;
  unsigned arm, deadline;
  std::array<std::map<unsigned, Window>, nodes> windows{};
};

// Each load installs a set of immutable opcode tables before first_round.
// A later load requires a real reset after the preceding round retires.
struct Load {
  unsigned first_round;
  std::map<unsigned, Image> images;
};

inline std::vector<Load> read_calreg(const char *path) {
  std::ifstream file(path);
  check(bool(file), std::string("cannot open CalReg file: ") + path);
  std::vector<Load> loads;
  Image *image = nullptr;
  std::string line;
  unsigned line_no = 0;
  while (std::getline(file, line)) {
    ++line_no;
    std::istringstream fields(line.substr(0, line.find('#')));
    std::string kind;
    if (!(fields >> kind))
      continue;
    auto field = [&](Mask limit = UINT32_MAX) -> unsigned {
      std::string text;
      fields >> text;
      return number(text, limit);
    };
    try {
      if (kind == "load") {
        unsigned first = field();
        check(loads.empty() ? first == 1
                            : first > loads.back().first_round &&
                                  !loads.back().images.empty(),
              "invalid load boundary");
        loads.push_back({first, {}});
        image = nullptr;
      } else if (kind == "schedule") {
        check(!loads.empty(), "expected load before schedule");
        unsigned opcode = field(6);
        std::string mask;
        fields >> mask;
        Mask members = number(mask, present);
        unsigned lead = field(), deadline = field();
        check(opcode && members && lead >= arm && deadline > lead,
              "invalid schedule");
        auto [it, inserted] =
            loads.back().images.emplace(opcode, Image{members, lead, deadline});
        check(inserted, "duplicate opcode in load");
        image = &it->second;
      } else {
        check(kind == "window" && image, "expected window under schedule");
        unsigned n = field(nodes - 1), start = field(), duration = field(),
                 source = field(nodes - 1), ports = field(31);
        auto &table = image->windows[n];
        check(ports && duration && start > image->arm &&
                  Mask{start} + duration <= image->deadline &&
                  table.size() < 64,
              "invalid window or CalReg full");
        auto [it, inserted] =
            table.emplace(start, Window{source, ports, duration});
        check(inserted &&
                  (it == table.begin() ||
                   std::prev(it)->first + std::prev(it)->second.duration <=
                       start) &&
                  (std::next(it) == table.end() ||
                   start + duration <= std::next(it)->first),
              "overlapping windows");
      }
      std::string extra;
      check(!(fields >> extra), "extra CalReg field");
    } catch (const std::exception &e) {
      throw std::runtime_error(std::string(path) + ":" +
                               std::to_string(line_no) + ": " + e.what());
    }
  }
  check(loads.empty() || !loads.back().images.empty(), "empty CalReg load");
  return loads;
}

// Read the injection time from the supplied local window. Only check that
// each hop has its corresponding reservation, never synthesize missing slots.
inline unsigned launch_tick(const Image &image, unsigned source) {
  for (auto &[tick, window] : image.windows[source])
    if (window.ports & 1) {
      check(window.source == source, "wrong source on local port");
      return tick;
    }
  throw std::runtime_error("missing local window for source " +
                           std::to_string(source));
}

inline void validate_image(const Round &round, const Image &image) {
  check(round.members == image.members, "CalReg membership mismatch");
  for (unsigned s = 0; s < nodes; ++s) {
    const auto &task = round.tasks[s];
    if (!task.rows)
      continue;
    auto start = launch_tick(image, s);
    traverse(round, s, [&](unsigned n, unsigned parent, unsigned depth) {
      Mask tick = Mask{start} + depth * latency;
      auto &table = image.windows[n];
      auto it = table.find(unsigned(tick));
      unsigned ingress = n == s ? 1 : port(n, parent);
      check(tick < image.deadline && it != table.end() &&
                it->second.source == s && (it->second.ports & ingress) &&
                it->second.duration >= task.count(),
            "missing or incompatible reservation at node " + std::to_string(n) +
                " for source " + std::to_string(s) + " tick " +
                std::to_string(tick));
    });
  }
}

inline void validate_inputs(std::vector<Round> &rounds,
                            const std::vector<Load> &loads) {
  for (auto &round : rounds) {
    validate_destinations(round);
    check(!round.members || !loads.empty(), "missing network schedule");
  }
  if (loads.empty())
    return;
  check(loads.back().first_round <= rounds.size(), "load past last round");
  for (unsigned i = 0; i < loads.size(); ++i) {
    auto end =
        i + 1 < loads.size() ? loads[i + 1].first_round - 1 : rounds.size();
    for (auto k = loads[i].first_round - 1; k < end; ++k) {
      auto &round = rounds[k];
      if (!round.members)
        continue;
      auto it = loads[i].images.find(round.opcode);
      check(it != loads[i].images.end(),
            "missing CalReg opcode in round " + std::to_string(k + 1));
      validate_image(round, it->second);
    }
  }
}
} // namespace fixture
