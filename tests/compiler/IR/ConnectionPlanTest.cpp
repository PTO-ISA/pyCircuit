// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/ConnectionPlan.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Parser/Parser.h"
#include "gtest/gtest.h"
#include <vector>

namespace {
namespace gfir = acir::gfir;

class ConnectionPlanTest : public ::testing::Test {
protected:
  mlir::MLIRContext context;
  void SetUp() override {
    context.loadDialect<acir::ac::ACIRDialect, gfir::GFIRDialect>();
  }
};

TEST_F(ConnectionPlanTest, BroadcastsSelectedProducerLaneToEverySink) {
  auto package = mlir::parseSourceString<mlir::ModuleOp>(R"mlir(
!byte = !ac.bits<8>
module attributes {gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.module @pins.Relay(%x: !byte) -> (!byte)
      attributes {domains = ["default"], input_names = ["x"], output_names = ["out"], source_owner = {package = "", path = "pins.py"}} {
    gfir.yield %x : !byte
  }
  gfir.module @pins.Top(%x: !byte) -> (!byte)
      attributes {domains = ["default"], input_names = ["x"], output_names = ["out"], source_owner = {package = "", path = "pins.py"}} {
    gfir.instance @producer of @pins.Relay
    gfir.instance @sink of @pins.Relay
    %src = gfir.call @producer(%x) : (!byte) -> !byte
    %one = "ac.static.get"(%src) <{kind = "select", sources = array<i32: 0>,
        indices = array<i32: 1>, values = []}> : (!byte) -> !byte
    %dst = gfir.call @sink(%one) : (!byte) -> !byte
    "gfir.static_for"() <{index = "i", count = 2 : i64, iter_args = []}> ({
    ^bb0(%i: i64):
      "gfir.static_bind"(%src, %i) <{names = ["i"], active = array<i32: 0, 1>,
          targets = [["index", ["name", "producer"], ["name", "i"]]],
          expression = ["call", ["name", "Relay"], ["name", "x"]]}> : (!byte, i64) -> ()
      "gfir.static_bind"(%dst, %i) <{names = ["i"], active = array<i32: 0, 1>,
          targets = [["index", ["name", "sink"], ["name", "i"]]],
          expression = ["call", ["name", "Relay"], ["name", "one"]]}> : (!byte, i64) -> ()
      "gfir.static_yield"() <{names = []}> : () -> ()
    }) : () -> ()
    %out = "ac.static.get"(%dst) <{kind = "select", sources = array<i32: 0>,
        indices = array<i32: 0>, values = []}> : (!byte) -> !byte
    gfir.yield %out : !byte
  }
  gfir.root @pins.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}]}
}
)mlir", &context);
  ASSERT_TRUE(package);
  auto program = gfir::analyzeProgram(*package);
  ASSERT_TRUE(mlir::succeeded(program));
  auto &root = program->definitions[program->rootIndex];
  ASSERT_TRUE(root.connections);
  auto *producer = mlir::SymbolTable::lookupSymbolIn(root.module, "producer");
  auto *sink = mlir::SymbolTable::lookupSymbolIn(root.module, "sink");
  ASSERT_NE(producer, nullptr);
  ASSERT_NE(sink, nullptr);
  const auto &plan = *root.connections;
  auto inputs = plan.inputs(sink);
  ASSERT_EQ(inputs.size(), 1u);
  auto selected = plan.value(inputs.front());
  ASSERT_TRUE(selected);
  // The scalar selection itself has one result. Only the connection to
  // the array composes this with a broadcast into both consumer lanes.
  EXPECT_EQ(plan.selection(selected.getDefiningOp()).indices,
            (std::vector<unsigned>{1}));
  const auto &edge = plan.connections()[inputs.front().group];
  EXPECT_EQ(edge.consumer, sink);
  EXPECT_EQ(edge.provider, producer);
  EXPECT_EQ(plan.mapping(edge.mapping).indices, (std::vector<unsigned>{1, 1}));
}

TEST_F(ConnectionPlanTest, RawQueuePinsFollowHandshakeRoles) {
  auto package = mlir::parseSourceString<mlir::ModuleOp>(R"mlir(
!bit = !ac.bits<1>
!byte = !ac.bits<8>
module attributes {gfir.contract = 1 : i64, gfir.hierarchy = 1 : i64, gfir.profile = "pycircuit-v1"} {
  gfir.primitive @Pipe native "fifo" version 1 {depth = 2 : i64, element = !byte, latency = 1 : i64, ready_policy = "local_occupancy"}
  gfir.module @pins.Top(%take: !bit, %payload: !byte, %send: !bit) -> (!bit, !bit, !byte)
      attributes {domains = ["default"], input_names = ["take", "payload", "send"], output_names = ["ready", "valid", "head"], source_owner = {package = "", path = "pins.py"}} {
    gfir.instance @q of @Pipe
    %valid, %head = gfir.call @q["raw_out"](%take) : (!bit) -> (!bit, !byte)
    %ready = gfir.call @q["raw_in"](%send, %payload) : (!bit, !byte) -> !bit
    gfir.yield %ready, %valid, %head : !bit, !bit, !byte
  }
  gfir.root @pins.Top kind "module" {domains = [{clock = {generated = "pyc_clk"}, edge = "rising", name = "default", reset = {generated = "pyc_rst"}}]}
}
)mlir", &context);
  ASSERT_TRUE(package);
  auto program = gfir::analyzeProgram(*package);
  ASSERT_TRUE(mlir::succeeded(program));
  auto &root = program->definitions[program->rootIndex];
  ASSERT_TRUE(root.connections);
  auto *queue = mlir::SymbolTable::lookupSymbolIn(root.module, "q");
  ASSERT_NE(queue, nullptr);
  EXPECT_TRUE(root.connections->inputs(queue).empty());
  auto pins = root.connections->rawQueue(queue);
  auto &body = root.module.getBody().front();
  EXPECT_EQ(pins.valid, body.getArgument(2));
  EXPECT_EQ(pins.data, body.getArgument(1));
  EXPECT_EQ(pins.take, body.getArgument(0));
}
} // namespace
