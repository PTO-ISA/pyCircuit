#pragma once

#include "../workload.hpp"

namespace wse::cal {
constexpr unsigned latency = 1, links = 134, fifo_depth = 4, arm = 8;

// Results 40 and 41 report the Calendar domain and fabric occupancy.
constexpr std::array requests = {
    &Inputs::collective0,  &Inputs::collective1,  &Inputs::collective2,
    &Inputs::collective3,  &Inputs::collective4,  &Inputs::collective5,
    &Inputs::collective6,  &Inputs::collective7,  &Inputs::collective8,
    &Inputs::collective9,  &Inputs::collective10, &Inputs::collective11,
    &Inputs::collective12, &Inputs::collective13, &Inputs::collective14,
    &Inputs::collective15, &Inputs::collective16, &Inputs::collective17,
    &Inputs::collective18, &Inputs::collective19, &Inputs::collective20,
    &Inputs::collective21, &Inputs::collective22, &Inputs::collective23,
    &Inputs::collective24, &Inputs::collective25, &Inputs::collective26,
    &Inputs::collective27, &Inputs::collective28, &Inputs::collective29,
    &Inputs::collective30, &Inputs::collective31, &Inputs::collective32,
    &Inputs::collective33, &Inputs::collective34, &Inputs::collective35,
    &Inputs::collective36, &Inputs::collective37, &Inputs::collective38,
    &Inputs::collective39};
constexpr std::array statuses = {
    &Outputs::result_42, &Outputs::result_43, &Outputs::result_44,
    &Outputs::result_45, &Outputs::result_46, &Outputs::result_47,
    &Outputs::result_48, &Outputs::result_49, &Outputs::result_50,
    &Outputs::result_51, &Outputs::result_52, &Outputs::result_53,
    &Outputs::result_54, &Outputs::result_55, &Outputs::result_56,
    &Outputs::result_57, &Outputs::result_58, &Outputs::result_59,
    &Outputs::result_60, &Outputs::result_61, &Outputs::result_62,
    &Outputs::result_63, &Outputs::result_64, &Outputs::result_65,
    &Outputs::result_66, &Outputs::result_67, &Outputs::result_68,
    &Outputs::result_69, &Outputs::result_70, &Outputs::result_71,
    &Outputs::result_72, &Outputs::result_73, &Outputs::result_74,
    &Outputs::result_75, &Outputs::result_76, &Outputs::result_77,
    &Outputs::result_78, &Outputs::result_79, &Outputs::result_80,
    &Outputs::result_81};
static_assert(requests.size() == nodes && statuses.size() == nodes);
} // namespace wse::cal
