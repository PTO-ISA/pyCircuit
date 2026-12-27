#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;
namespace acir::gfir {

void TransactionAnalysis::print(const StructuredProgram &program,
                                llvm::raw_ostream &out) const {
  const auto &hier = *program.hierarchy;
  auto path = [&](unsigned owner) { return hier.describe("root", owner); };
  auto name = [](Operation *op) { return SymbolTable::getSymbolName(op).getValue(); };
  auto describeValue = [&](unsigned owner, Value value) {
    if (auto read = value.getDefiningOp<ReadOp>()) {
      out << path(owner) << "." << read.getState();
    } else if (auto constant = value.getDefiningOp<ac::BitsConstantOp>()) {
      out << constant.getValue();
    } else if (Operation *source = value.getDefiningOp()) {
      out << source->getName().getStringRef();
    } else {
      out << "input " << path(owner) << " #" << cast<BlockArgument>(value).getArgNumber();
    }
  };
  for (auto [id, occurrence] : llvm::enumerate(hier.occurrences)) {
    auto &def = program.definitions[occurrence.definition];
    ModuleOp module = def.module;
    out << "instance " << path(id) << " definition " << module.getSymName() << "\n";
    for (auto [ordinal, target] : llvm::enumerate(occurrence.references)) {
      auto row = cast<DictionaryAttr>(module.getRefFormalsAttr()[ordinal]);
      out << "ref " << path(id) << "." << row.getAs<StringAttr>("name").getValue()
          << " -> " << path(target) << "\n";
    }
    if (def.clocked)
      for (VarOp var : def.clocked->variables) {
        unsigned writers = 0;
        if (auto state = states.find({id, var}); state != states.end()) {
          const auto &writes = state->second.writes;
          for (auto [i, write] : llvm::enumerate(writes))
            if (!i || writes[i - 1].transaction != write.transaction)
              ++writers;
        }
        out << "owner " << path(id) << "." << var.getSymName() << " commit "
            << path(id) << " writers=" << writers << "\n";
      }
  }
  for (auto &resource : resources)
    out << "resource " << path(resource.ownerOccurrence) << "." << name(resource.declaration) << "\n";

  using K = BoundEffect::Kind;
  static constexpr const char *labels[] = {"call", "read", "write", "guard", "queue",
      "memory", "effect", "return", "if", "loop"};
  for (const auto &tx : transactions) {
    out << "transaction " << path(tx.originOccurrence) << "." << name(tx.rule)
        << " guards=" << tx.required << "\n";
    for (auto [ordinal, effect] : llvm::enumerate(tx.effects)) {
      out << "  " << labels[effect.kind];
      if (effect.target)
        out << " " << path(effect.ownerOccurrence) << "." << name(effect.target);
      if (effect.kind == K::Queue || effect.kind == K::Memory)
        out << "." << cast<CallOp>(effect.site).getInterfaceAttr().getValue();
      if (auto obs = dyn_cast<EffectOp>(effect.site))
        out << " " << obs.getKind();
      out << " step=" << ordinal << " frame=" << effect.frame << " path=" << effect.path;
      if (effect.previousWrite.kind == ReachingWrite::Single)
        out << " candidate=" << effect.previousWrite.step;
      else if (effect.previousWrite.kind == ReachingWrite::Merged)
        out << " candidate=merged";
      if (effect.caller)
        out << " caller=" << *effect.caller;
      if (effect.predicate) {
        auto p = *effect.predicate;
        out << " requires=" << (p.positive ? "" : "!") << "v" << p.atom;
        if (auto source = sources.find(p.atom); source != sources.end()) {
          auto [owner, value] = source->second;
          out << " source=";
          if (auto cmp = value.getDefiningOp<ac::BitsCompareOp>()) {
            describeValue(owner, cmp->getOperand(0));
            out << " " << cmp.getPredicate() << " ";
            describeValue(owner, cmp->getOperand(1));
          } else {
            describeValue(owner, value);
          }
        }
      }
      out << "\n";
    }
  }
  for (unsigned id = 1; id < conditions.size(); ++id) {
    auto &term = conditions.term(id);
    out << "condition " << id << " parent=" << term.parent << " "
        << (term.literal.positive ? "" : "!") << "v" << term.literal.atom << "\n";
  }
  out << "stats summaries=" << summaries.size() << " calls=" << bindings
      << " accesses=" << accesses << " comparisons=" << comparisons
      << " queries=" << conditions.queries() << " hits=" << conditions.cacheHits() << "\n";
}
} // namespace acir::gfir
