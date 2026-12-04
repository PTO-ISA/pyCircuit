// Resolve Queue syntax before lowering to SAC resources.
bool Importer::queueCall(const AstNode &node) const {
  if (node.kind() != "Call") return false;
  auto function = node.child("func");
  return intrinsic(function.kind() == "Subscript" ? function.child("value")
                                                  : function, "queue");
}
FailureOr<SmallVector<StringRef, 3>>
Importer::queueTargets(const AstNode &assignment) const {
  auto diagnostic = [&] {
    return mlir::emitError(assignment.location(b.getContext(), source.path));
  };
  if (assignment.kind() != "Assign" || assignment.array("targets").size() != 1)
    return diagnostic() << "queue requires one handle or three-name Tuple assignment";
  auto target = assignment.item("targets", 0);
  if (target.kind() != "Name" &&
      (target.kind() != "Tuple" || target.array("elts").size() != 3))
    return diagnostic() << "queue requires one ordinary Name or exactly three ordinary Names";
  SmallVector<StringRef, 3> result;
  unsigned count = target.kind() == "Name" ? 1 : 3;
  for (unsigned i = 0; i < count; ++i) {
    auto element = count == 1 ? target : target.item("elts", i);
    if (element.kind() != "Name")
      return diagnostic() << "queue targets must be ordinary Names";
    StringRef name = element.string("id");
    if (name.empty() ||
        llvm::is_contained(ArrayRef<StringRef>{"pyc_clk", "pyc_rst", "module",
                                               "rule", "system", "queue", "log",
                                               "report", "bool", "int", "range",
                                               "Annotated"}, name) ||
        names.contains(name) || structs.contains(name) || behavioralRules.contains(name))
      return diagnostic() << "queue target shadows a reserved/source binding: '" << name << "'";
    if (llvm::is_contained(result, name))
      return diagnostic() << "queue targets must be distinct Names";
    result.push_back(name);
  }
  return result;
}
