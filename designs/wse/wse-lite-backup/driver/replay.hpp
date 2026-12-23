#pragma once

#include "../model/sync_sram.hpp"
#include "checker.hpp"
#include "swimlanes.hpp"
#include <bit>
#include <iostream>
#include <set>
#include <sstream>
#include <vector>

namespace wse {

// Read-only program image and execution monitor. Fetch addresses come from the
// PE.
class Replay {
  static constexpr unsigned count = nodes * pes;
  struct Op {
    std::string name, record;
    bool external = false;
    dma::Command cmd{};
    unsigned offset{}, value{}, group{};
  };
  struct PE {
    std::vector<Op> code;
    unsigned membership = 0;
    Mask since = 1;
    const Op *issued = nullptr;
    const Op *at(unsigned address) const {
      check(address <= code.size(), "PE fetched beyond program");
      return address == code.size() ? nullptr : &code[address];
    }
  };
  std::array<PE, count> streams;
  std::array<std::array<DescriptorMonitor, tags>, nodes> monitors{};
  unsigned first_core;
  bool traffic = false;
  Mask cube = 0, vec = 0, lsu = 0, pto_issued = 0;
  Mask submitted = 0, completed = 0, notifications = 0, wait_cycles = 0,
       peak = 0;
  size_t remaining = 0;

  static dma::Command decode(std::istream &row, const std::string &name) {
    using gfsim::Bits;
    dma::Command cmd{};
    Mask id = 0;
    if (name == "DMA_GET" || name == "DMA_PUT") {
      int slot = -1, notify = -1;
      unsigned peer{}, rows{}, bytes{}, src{}, ss{}, dst{}, ds{}, value{};
      row >> id >> slot >> peer >> rows >> bytes >> src >> ss >> dst >> ds >>
          notify >> value;
      check(slot >= -1 && slot < int(tags) && peer < nodes && rows && bytes,
            "bad DMA descriptor");
      cmd.kind = Bits<3>{name == "DMA_GET" ? Get : Put};
      cmd.fixed = Bits<1>{slot >= 0};
      cmd.slot = Bits<1>{unsigned(slot >= 0 ? slot % 2 : 0)};
      cmd.desc = {
          Bits<64>{id},         Bits<6>{peer},
          Bits<32>{rows},       Bits<32>{bytes},
          Bits<32>{src},        Bits<32>{dst},
          Bits<32>{ss},         Bits<32>{ds},
          Bits<1>{notify >= 0}, Bits<32>{unsigned(notify >= 0 ? notify : 0)},
          Bits<32>{value}};
    } else if (name == "WAIT_EVENT" || name == "RELEASE_EVENT") {
      row >> id;
      cmd.kind = Bits<3>{name == "WAIT_EVENT" ? WaitEvent : ReleaseEvent};
      cmd.desc.event_id = Bits<64>{id};
    } else if (name == "WAIT_ALL") {
      cmd.kind = Bits<3>{WaitAll};
    } else {
      throw std::runtime_error("unknown PE instruction " + name);
    }
    return cmd;
  }

public:
  Replay(std::istream &input, unsigned selected) : first_core(selected) {
    using gfsim::Bits;
    std::array<std::set<unsigned>, 8> members;
    std::string line;
    std::getline(input, line);
    check(line == "traffic" || line == "program",
          "expected decoded PE workload");
    traffic = line == "traffic";
    std::set<std::pair<unsigned, Mask>> ids;
    while (std::getline(input, line)) {
      std::istringstream row(line);
      std::string first;
      row >> first;
      if (first == "CALREG")
        break;
      if (first == "GROUP") {
        unsigned id, member;
        check(bool(row >> id) && members.at(id).empty(), "invalid group");
        while (row >> member) {
          check(member < count && members[id].insert(member).second,
                "invalid PE member");
          streams[member].membership |= bit(id);
        }
        check(!members[id].empty(), "empty group");
        continue;
      }
      unsigned lane = std::stoul(first);
      check(lane / pes >= first_core &&
                lane / pes < first_core + requests.size(),
            "invalid PE");
      auto &op = streams[lane].code.emplace_back();
      check(streams[lane].code.size() <= UINT32_MAX, "PE trace too long");
      row >> op.name;
      if (op.name == "EXTERNAL_FLAG") {
        op.external = true;
        op.name = "WAIT_FLAG";
      }
      if (op.name == "PTO") {
        unsigned shared{};
        row >> op.name >> shared;
        auto it = std::find(opcodes.begin() + 1, opcodes.end(), op.name);
        check(it != opcodes.end() && shared <= 3,
              "unsupported PTO op " + op.name);
        auto ticket = streams[lane].code.size();
        op.cmd.pto = {gfsim::Bits<5>{unsigned(it - opcodes.begin())},
                      gfsim::Bits<32>{ticket}, gfsim::Bits<2>{shared}};
        std::getline(row >> std::ws, op.record);
      } else if (op.name == "WAIT_FLAG" || op.name == "SIGNAL") {
        row >> op.offset >> op.value;
        op.cmd.ctrl.kind = Bits<3>{op.external           ? 4u
                                   : op.name == "SIGNAL" ? 1u
                                                         : 2u};
        op.cmd.ctrl.offset = Bits<32>{op.offset};
        op.cmd.ctrl.value = Bits<32>{op.value};
#ifndef WSE_CORE_ONLY
      } else if (op.name.starts_with("CALENDAR_")) {
        check(lane % pes == 0, "only PE 0 owns the Calendar endpoint");
        row >> op.offset;
        check(op.offset, "invalid calendar round");
        unsigned kind = 7;
        if (op.name == "CALENDAR_POST_RECEIVE") {
          kind = 5;
          std::getline(row >> std::ws, op.record);
        } else if (op.name == "CALENDAR_ALIGN")
          kind = 6;
        else if (op.name == "CALENDAR_DRAIN_SEND")
          op.value = 1;
        else if (op.name == "CALENDAR_WAIT_ROUND")
          op.value = 2;
        else
          check(op.name == "CALENDAR_WAIT_RECEIVE",
                "unknown Calendar operation");
        op.cmd.ctrl.kind = Bits<3>{kind};
        op.cmd.ctrl.offset = Bits<32>{op.offset};
        op.cmd.ctrl.value = Bits<32>{op.value};
#endif
      } else if (op.name == "BARRIER") {
        row >> op.group;
        op.cmd.ctrl.kind = Bits<3>{3};
        op.cmd.ctrl.group = Bits<3>{op.group};
        check(members.at(op.group).contains(lane), "PE is not a group member");
      } else {
        op.cmd = decode(row, op.name);
        if (op.cmd.kind.value() == Get || op.cmd.kind.value() == Put)
          check(ids.emplace(lane / pes, op.cmd.desc.event_id.value()).second,
                "duplicate request ID on the same Core");
      }
      check(bool(row), "incomplete PE instruction");
      ++remaining;
    }
    check(remaining, "no PE instructions");
  }

#ifndef WSE_CORE_ONLY
  std::vector<cal::Round> calendar_rounds() const {
    // Programs are grouped by PE, not by time. Assemble the round images
    // without imposing an order on independent PE streams.
    std::map<unsigned, cal::Round> images;
    for (unsigned n = 0; n < nodes; ++n)
      for (const auto &op : streams[n * pes].code)
        if (op.cmd.ctrl.kind.value() == 5) {
          std::istringstream row(op.record);
          images[op.offset].post(n, row);
        }
    std::vector<cal::Round> rounds;
    for (auto &[id, image] : images) {
      check(id == rounds.size() + 1,
            "Calendar rounds must start at one without gaps");
      rounds.push_back(std::move(image));
    }
    for (unsigned n = 0; n < nodes; ++n) {
      std::vector<unsigned> expected;
      for (unsigned i = 0; i < rounds.size(); ++i) {
        if (rounds[i].members & bit(n))
          expected.push_back(i + 1);
      }
      size_t next = 0;
      bool posted = false;
      unsigned fence = 0;
      for (const auto &op : streams[n * pes].code) {
        auto kind = op.cmd.ctrl.kind.value();
        if (kind < 5)
          continue;
        if (kind == 7) {
          check(std::find(expected.begin(), expected.begin() + next,
                          op.offset) != expected.begin() + next,
                "Calendar wait before alignment");
          if (op.offset == fence && op.value == 2)
            fence = 0;
        } else {
          check(!fence && next < expected.size() &&
                    op.offset == expected[next] && kind == (posted ? 6u : 5u),
                "expected Calendar post and align in member order");
          if (posted) {
            if (rounds[op.offset - 1].fences & bit(n))
              fence = op.offset;
            ++next;
          }
          posted = !posted;
        }
      }
      check(!fence, "fenced Calendar member must WAIT_ROUND");
      check(next == expected.size(),
            "missing Calendar member on Core " + std::to_string(n));
    }
    return rounds;
  }
#endif

  dma::CoreRequests inputs(unsigned n, const core::CoreStatus &last,
                           const SyncSram &ram) const {
    auto head = [&](unsigned pe) {
      const auto &image = streams[n * pes + pe];
      auto *op = image.at((last.*engines[pe]).fetch.value());
      auto cmd = op ? op->cmd : dma::Command{};
      cmd.ctrl.membership = gfsim::Bits<8>{image.membership};
      if (cmd.ctrl.kind.value() == 2)
        cmd.ctrl.word = gfsim::Bits<32>{ram.read(cmd.ctrl.offset.value())};
      return cmd;
    };
    return {gfsim::Bits<1>{traffic}, head(0), head(1), head(2), head(3)};
  }

  // Compare each hardware completion against the previous accepted instruction,
  // including bubbles, back-to-back issues and the last one after PC
  // exhaustion.
  bool observe(unsigned n, const core::CoreStatus &s, Mask cycle,
               Swimlanes *trace) {
    for (unsigned i = 0; i < pes; ++i) {
      auto &stream = streams[n * pes + i];
      const auto &e = s.*engines[i];
      const Op *op = stream.issued;
      auto retire = [&](const pe::Token &done, const char *unit,
                        Mask &counter) {
        if (!done.opcode.value())
          return;
        check(op && done.ticket == op->cmd.pto.ticket &&
                  done.opcode == op->cmd.pto.opcode &&
                  done.shared == op->cmd.pto.shared && stream.since == cycle,
              "unexpected PTO completion");
        if (trace)
          trace->pto(n, i, op->name, unit, done, cycle, op->record);
        ++counter;
        op = nullptr;
      };
      retire(e.cube, "Cube", cube);
      retire(e.vec, "Vec", vec);
      retire(e.lsu, "LSU", lsu);
      check(!op, "missing PTO completion");
      stream.issued = nullptr;
    }
    bool progress = false;
    const auto &hw = s.dma;
    auto &watch = monitors[n];
    if (s.pgas.launched.value())
      watch[hw.selected.slot.value()].observe(hw.selected);
    peak = std::max(peak, Mask(std::popcount(s.pgas.outstanding.value())));
    for (unsigned tag = 0; tag < tags; ++tag) {
      const auto &event = hw.*completions[tag];
      check(!event.notify.value() || event.finished.value(),
            "early DMA notification");
      if (!event.finished.value())
        continue;
      check(!(s.pgas.outstanding.value() & bit(tag)),
            "DMA row still in flight");
      auto &monitor = watch[tag];
      monitor.finish(event);
      if (trace) {
        auto &d = monitor.command.desc;
        trace->dma(n, tag,
                   monitor.command.kind.value() == Put ? "DMA_PUT" : "DMA_GET",
                   event.event_id.value(), monitor.start, cycle,
                   d.rows.value() * d.length.value(),
                   event.notify.value() ? int(event.offset.value()) : -1,
                   event.value.value());
      }
      if (event.notify.value()) {
        ++notifications;
      }
      ++completed;
      progress = true;
    }
    for (unsigned pe = 0; pe < pes; ++pe) {
      auto &stream = streams[n * pes + pe];
      const auto &execution = s.*engines[pe];
      auto *op = stream.at(execution.pc.value());
      check(bool(execution.halted.value()) == !op, "unexpected PE halt");
      if (!op)
        continue;
      if (hw.fault.value() & bit(pe))
        throw std::runtime_error("Core " + std::to_string(n) + " PE " +
                                 std::to_string(pe) + " rejected " + op->name +
                                 " request " +
                                 std::to_string(op->cmd.desc.event_id.value()));
      if (!execution.accepted.value()) {
        if (op->name.starts_with("WAIT") || op->name == "BARRIER")
          ++wait_cycles;
        continue;
      }
      if (op->cmd.kind.value() == Get || op->cmd.kind.value() == Put) {
        auto bits = (hw.allocated.value() >> (pe * 2)) & 3;
        check(bits == 1 || bits == 2, "invalid slot grant");
        watch[2 * pe + (bits == 2)].submitted(op->cmd, cycle);
        ++submitted;
      }
      if (op->cmd.pto.opcode.value()) {
        stream.issued = op;
        ++pto_issued;
      }
      if (trace && !stream.issued)
        trace->pe(n, pe, op->external ? "External WAIT_FLAG" : op->name,
                  op->cmd.desc.event_id.value(), stream.since, cycle,
                  op->offset, op->value, op->group);
      --remaining;
      stream.since = cycle + 1;
      progress = true;
    }
    return progress;
  }

  std::string blocked(const std::array<core::CoreStatus, nodes> &status) const {
    std::ostringstream out;
    out << "PE program made no progress";
    for (unsigned i = 0; i < count; ++i) {
      auto pc = (status[i / pes].*engines[i % pes]).pc.value();
      if (auto *op = streams[i].at(pc)) {
        out << "\nCore " << i / pes << " PE " << i % pes << " at " << op->name;
        if (op->name == "WAIT_FLAG")
          out << " offset " << op->offset << " expected " << op->value;
        if (op->name == "BARRIER")
          out << " group " << op->group;
        if (op->name == "WAIT_EVENT")
          out << " request " << op->cmd.desc.event_id.value();
      }
    }
    return out.str();
  }

  void report() const {
    check(submitted == completed && !remaining, "unfinished PE program");
    check(pto_issued == cube + vec + lsu, "missing PTO instruction");
    if (pto_issued)
      std::cout << "pto,completed," << pto_issued << ",cube," << cube << ",vec,"
                << vec << ",lsu," << lsu << '\n';
    std::cout << "pypto,mode," << (traffic ? "traffic" : "program")
              << ",dma_completed," << completed << ",notifications,"
              << notifications << ",peak_core_inflight," << peak
              << ",wait_pe_cycles," << wait_cycles << '\n';
  }
};
} // namespace wse
