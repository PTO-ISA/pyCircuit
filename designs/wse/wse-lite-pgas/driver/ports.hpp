#pragma once

#include "pycircuit_system.hpp"
#include <array>

namespace wse {
using Inputs = pyc_dut::Inputs;
using Outputs = pyc_dut::Outputs;

// Fixed mesh geometry and DMA dimensions for the adapter and checks.
constexpr unsigned rows = 5, cols = 8, nodes = rows * cols;
constexpr unsigned pes = 4, tags = 2 * pes, payload = 52;

constexpr std::array engines = {&core::CoreStatus::pe0, &core::CoreStatus::pe1,
                                &core::CoreStatus::pe2, &core::CoreStatus::pe3};

#ifdef WSE_CORE_ONLY
constexpr std::array requests = {&Inputs::task0};
constexpr std::array statuses = {&Outputs::result_1};
#else
// Four PE command heads and one status bundle per Core, in row-major order.
constexpr std::array requests = {
    &Inputs::task0,  &Inputs::task1,  &Inputs::task2,  &Inputs::task3,
    &Inputs::task4,  &Inputs::task5,  &Inputs::task6,  &Inputs::task7,
    &Inputs::task8,  &Inputs::task9,  &Inputs::task10, &Inputs::task11,
    &Inputs::task12, &Inputs::task13, &Inputs::task14, &Inputs::task15,
    &Inputs::task16, &Inputs::task17, &Inputs::task18, &Inputs::task19,
    &Inputs::task20, &Inputs::task21, &Inputs::task22, &Inputs::task23,
    &Inputs::task24, &Inputs::task25, &Inputs::task26, &Inputs::task27,
    &Inputs::task28, &Inputs::task29, &Inputs::task30, &Inputs::task31,
    &Inputs::task32, &Inputs::task33, &Inputs::task34, &Inputs::task35,
    &Inputs::task36, &Inputs::task37, &Inputs::task38, &Inputs::task39};
constexpr std::array statuses = {
    &Outputs::result_0,  &Outputs::result_1,  &Outputs::result_2,
    &Outputs::result_3,  &Outputs::result_4,  &Outputs::result_5,
    &Outputs::result_6,  &Outputs::result_7,  &Outputs::result_8,
    &Outputs::result_9,  &Outputs::result_10, &Outputs::result_11,
    &Outputs::result_12, &Outputs::result_13, &Outputs::result_14,
    &Outputs::result_15, &Outputs::result_16, &Outputs::result_17,
    &Outputs::result_18, &Outputs::result_19, &Outputs::result_20,
    &Outputs::result_21, &Outputs::result_22, &Outputs::result_23,
    &Outputs::result_24, &Outputs::result_25, &Outputs::result_26,
    &Outputs::result_27, &Outputs::result_28, &Outputs::result_29,
    &Outputs::result_30, &Outputs::result_31, &Outputs::result_32,
    &Outputs::result_33, &Outputs::result_34, &Outputs::result_35,
    &Outputs::result_36, &Outputs::result_37, &Outputs::result_38,
    &Outputs::result_39};
static_assert(requests.size() == nodes && statuses.size() == nodes);
#endif
constexpr std::array completions = {&dma::DmaStatus::c0, &dma::DmaStatus::c1,
                                    &dma::DmaStatus::c2, &dma::DmaStatus::c3,
                                    &dma::DmaStatus::c4, &dma::DmaStatus::c5,
                                    &dma::DmaStatus::c6, &dma::DmaStatus::c7};
static_assert(completions.size() == tags);
} // namespace wse
