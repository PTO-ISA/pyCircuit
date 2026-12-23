#pragma once

#include "workload.hpp"
#include <iterator>
#include <map>

namespace wse::cal {
struct Window {
  unsigned source, ports, duration;
};
struct Image {
  Mask members;
  unsigned arm, deadline;
  std::array<std::map<unsigned, Window>, nodes> windows{};
};

// Each load installs a set of immutable opcode tables before first_round.
// A later load unlocks the tables after the preceding round retires.
struct Load {
  unsigned first_round;
  std::map<unsigned, Image> images;
};

inline std::vector<Load> read_calreg(std::istream &input) {
  std::vector<Load> loads;
  std::string kind;
  Image *image = nullptr;
  while (input >> kind) {
    if (kind == "load") {
      unsigned first;
      check(bool(input >> first) &&
                (loads.empty() ? first == 1
                               : first > loads.back().first_round &&
                                     !loads.back().images.empty()),
            "invalid load boundary");
      loads.push_back({first, {}});
      image = nullptr;
    } else if (kind == "schedule") {
      unsigned opcode, lead, deadline;
      Mask members;
      check(!loads.empty() &&
                bool(input >> opcode >> members >> lead >> deadline) &&
                opcode && opcode <= 6 && members && members <= present &&
                lead >= arm && deadline > lead,
            "invalid schedule");
      auto [it, inserted] =
          loads.back().images.emplace(opcode, Image{members, lead, deadline});
      check(inserted, "duplicate opcode in load");
      image = &it->second;
    } else {
      unsigned n, start, duration, source, ports;
      check(kind == "window" && image &&
                bool(input >> n >> start >> duration >> source >> ports) &&
                n < nodes && source < nodes && ports && ports <= 31 &&
                duration && start > image->arm &&
                Mask{start} + duration <= image->deadline,
            "invalid CalReg window");
      auto &table = image->windows[n];
      check(table.size() < 64, "CalReg full");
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
    check(round.local_only() || !loads.empty(), "missing network schedule");
  }
  if (loads.empty())
    return;
  check(loads.back().first_round <= rounds.size(), "load past last round");
  for (unsigned i = 0; i < loads.size(); ++i) {
    auto end =
        i + 1 < loads.size() ? loads[i + 1].first_round - 1 : rounds.size();
    for (auto k = loads[i].first_round - 1; k < end; ++k) {
      auto &round = rounds[k];
      if (round.local_only())
        continue;
      auto it = loads[i].images.find(round.opcode);
      check(it != loads[i].images.end(),
            "missing CalReg opcode in round " + std::to_string(k + 1));
      validate_image(round, it->second);
    }
  }
}
} // namespace wse::cal
