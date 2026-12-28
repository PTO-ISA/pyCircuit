#pragma once
#include "pycircuit_system.hpp"
#include <iostream>
#include <stdexcept>
#include <type_traits>
#include <utility>

using gfsim::Bits;
template <class T, class = void>
struct ComponentHasClock : std::false_type {};
template <class T>
struct ComponentHasClock<T, std::void_t<
    decltype(std::declval<T&>().pyc_7079635f636c6b),
    decltype(std::declval<T&>().pyc_7079635f727374)>> : std::true_type {};
template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<Bits<W>>::known(Bits<W>{value});
}
template <class Inputs, bool PhysicalClock>
struct ComponentClockOps;
template <class Inputs>
struct ComponentClockOps<Inputs, false> {
  static void clock(Inputs &, bool) {}
  static void reset(Inputs &, bool) {}
};
template <class Inputs>
struct ComponentClockOps<Inputs, true> {
  static void clock(Inputs &pins, bool high) {
    pins.pyc_7079635f636c6b = known<1>(high);
  }
  static void reset(Inputs &pins, bool high) {
    pins.pyc_7079635f727374 = known<1>(high);
  }
};
inline void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}

template <bool PhysicalClock>
struct ComponentT {
  pyc_dut dut;
  pyc_dut::Inputs pins{};
  ComponentT() {
    dut.system().Build();
    dut.system().Reset();
  }
  void edge(bool high) {
    ComponentClockOps<pyc_dut::Inputs, PhysicalClock>::clock(pins, high);
    dut.drive(pins);
    require(dut.system().Step() == gfsim::SimStepResult::Running,
            "component step failed");
  }
  auto cycle() {
    if constexpr (PhysicalClock) {
      edge(false);
      auto result = dut.sample();
      edge(true);
      return result;
    } else {
      edge(false);
      return dut.sample();
    }
  }
  void reset() {
    if constexpr (PhysicalClock) {
      ComponentClockOps<pyc_dut::Inputs, true>::reset(pins, true);
      cycle();
      ComponentClockOps<pyc_dut::Inputs, true>::reset(pins, false);
    } else {
      dut.system().Reset();
    }
  }
};
using Component = ComponentT<ComponentHasClock<pyc_dut::Inputs>::value>;
