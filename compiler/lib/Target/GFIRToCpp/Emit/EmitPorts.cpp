#include "Target/GFIRToCpp/Emit/EmitPorts.h"

#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"

namespace acir::gfir_to_cpp {

std::string emitPortsHeader(const PortModel &model) {
  std::string text;
  llvm::raw_string_ostream header(text);
  header << "#pragma once\n\n"
            "#include <gfsim/SimSystem.h>\n"
            "#include <gfsim/SystemRunner.h>\n"
            "#include <gfsim/wire.h>\n"
            "#include <memory>\n"
            "#include <span>\n"
            "#include \""
         << kSupportPath << "\"\n\n"
            "namespace pyc_root { struct Session; }\n\n"
            "// One successful Step commits one cycle. sample() returns that\n"
            "// cycle's pre-commit outputs, or the pending Evaluate() sample.\n"
            "class pyc_dut final {\n"
            "public:\n"
            "    struct Inputs {\n";
  for (const Port &input : model.inputs)
    header << "        gfsim::wire<" << input.type << "> " << input.name << ";\n";
  header << "    };\n"
            "    struct Outputs {\n";
  for (const Port &output : model.outputs)
    header << "        gfsim::wire<" << output.type << "> " << output.name << ";\n";
  header << R"cpp(    };

    explicit pyc_dut(std::size_t workers = 1);
    ~pyc_dut();
    pyc_dut(const pyc_dut&) = delete;
    pyc_dut& operator=(const pyc_dut&) = delete;
    void drive(const Inputs& inputs);
    Outputs sample() const;
    gfsim::SimSystem& system();
    const gfsim::ObservationSlots& observations() const;
    std::span<const gfsim::RunnerObservation> metadata() const;

private:
    std::unique_ptr<pyc_root::Session> impl_;
};
)cpp";
  return text;
}

std::string emitPortBindings(const PortModel &model) {
  std::string text;
  llvm::raw_string_ostream out(text);
  out << R"cpp(struct Ports {
    pyc_dut::Inputs pins{};
    pyc_dut::Outputs staged{}, visible{};
    bool valid = false;

    void load([[maybe_unused]] Model& model) const {
)cpp";
  for (const Port &input : model.inputs)
    out << "        if (!pins." << input.name << ".isFullyKnown())\n"
        << "            throw std::invalid_argument(\"unknown two-state input: "
        << input.name << "\");\n"
        << "        model." << input.member << " = pins." << input.name
        << ".value();\n";
  out << "    }\n"
         "    void capture([[maybe_unused]] const Model& model) {\n";
  for (auto [index, output] : llvm::enumerate(model.outputs))
    out << "        staged." << output.name << " = model.available_" << index
        << "\n            ? decltype(staged." << output.name << ")::known(model."
        << output.member << ")\n            : decltype(staged." << output.name
        << ")::unknown();\n";
  out << R"cpp(    }
    void publish() noexcept {
        visible = staged;
        valid = true;
    }
};

)cpp";
  return text;
}

std::string emitPortDriver(bool parallel) {
  std::string text;
  llvm::raw_string_ostream out(text);
  out << "pyc_dut::pyc_dut(std::size_t workers) : impl_(std::make_unique<pyc_root::Session>("
      << (parallel ? "workers" : "") << ")) {\n";
  if (parallel)
    out << "    if (workers == 0)\n"
           "        throw std::invalid_argument(\"worker count must be positive\");\n";
  else
    out << "    if (workers != 1)\n"
           "        throw std::invalid_argument(\"module driver requires one worker\");\n";
  out << "    if (!impl_->setup())\n"
         "        throw std::logic_error(\"DUT registration failed\");\n"
         "}\n"
      << R"cpp(pyc_dut::~pyc_dut() = default;
gfsim::SimSystem& pyc_dut::system() { return impl_->system; }
const gfsim::ObservationSlots& pyc_dut::observations() const { return impl_->slots; }
std::span<const gfsim::RunnerObservation> pyc_dut::metadata() const {
    return pyc_root::kMetadata;
}
void pyc_dut::drive(const Inputs& inputs) {
    if (impl_->system.HasPendingStep())
        throw std::logic_error("cannot change inputs during a pending cycle");
    impl_->root.ports.pins = inputs;
}
pyc_dut::Outputs pyc_dut::sample() const {
    const auto& ports = impl_->root.ports;
    if (impl_->system.HasPendingStep())
        return ports.staged;
    if (impl_->system.state() != gfsim::SimSystemState::Ready || !ports.valid)
        throw std::logic_error("no successful DUT sample");
    return ports.visible;
}
)cpp";
  return text;
}

} // namespace acir::gfir_to_cpp
