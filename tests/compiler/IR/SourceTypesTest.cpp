#include "pycircuit/Dialect/ACIR/ACIRAttributes.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"

#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/Diagnostics.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <string>
#include <utility>

namespace acir::ac {
namespace {

std::string integerDomain(llvm::StringRef lower, llvm::StringRef upper) {
  return "#ac.source_domain<{kind = \"integer\", lower = #ac.math_int<" +
         lower.str() + ">, upper = #ac.math_int<" + upper.str() + ">}>";
}

class SourceTypesTest : public ::testing::Test {
protected:
  SourceTypesTest() { context.loadDialect<ACIRDialect>(); }

  mlir::Attribute attributeRoundtrip(llvm::StringRef source) {
    auto value = mlir::parseAttribute(source, &context);
    EXPECT_TRUE(value) << source.str();
    if (!value)
      return {};
    std::string printed;
    llvm::raw_string_ostream stream(printed);
    value.print(stream);
    EXPECT_EQ(mlir::parseAttribute(printed, &context), value);
    return value;
  }

  void rejects(llvm::StringRef source) {
    SCOPED_TRACE(source.str());
    std::string diagnostics;
    mlir::ScopedDiagnosticHandler capture(&context, [&](mlir::Diagnostic &d) {
      llvm::raw_string_ostream stream(diagnostics);
      d.print(stream);
      return mlir::success();
    });
    EXPECT_FALSE(mlir::parseAttribute(source, &context));
    EXPECT_FALSE(diagnostics.empty());
  }

  std::string replace(std::string source, llvm::StringRef before,
                      llvm::StringRef after) {
    auto offset = source.find(before.str());
    EXPECT_NE(offset, std::string::npos);
    if (offset != std::string::npos)
      source.replace(offset, before.size(), after.str());
    return source;
  }

  mlir::MLIRContext context;
};

TEST_F(SourceTypesTest, RegisteredSourceDomainsRoundtrip) {
  auto boolean = attributeRoundtrip("#ac.source_domain<{kind = \"bool\"}>");
  auto integer = attributeRoundtrip(integerDomain("0", "2"));
  ASSERT_TRUE(mlir::isa<SourceDomainAttr>(boolean));
  ASSERT_TRUE(mlir::isa<SourceDomainAttr>(integer));
  EXPECT_NE(boolean, integer);
}

TEST_F(SourceTypesTest, MathematicalDomainsHaveNoPhysicalWidthLimit) {
  for (auto [lower, upper] :
       {std::pair{"-1", "1"},
        std::pair{"18446744073709551616", "18446744073709551617"},
        std::pair{"-340282366920938463463374607431768211456",
                  "340282366920938463463374607431768211456"}}) {
    auto domain = attributeRoundtrip(integerDomain(lower, upper));
    ASSERT_TRUE(mlir::isa<SourceDomainAttr>(domain));
    const auto fields = mlir::cast<SourceDomainAttr>(domain).getValue();
    EXPECT_EQ(fields.getAs<MathIntAttr>("lower").getCanonicalValue(), lower);
    EXPECT_EQ(fields.getAs<MathIntAttr>("upper").getCanonicalValue(), upper);
    EXPECT_FALSE(fields.get("storage"));
    EXPECT_FALSE(fields.get("interpretation"));
  }
}

TEST_F(SourceTypesTest, DomainsRejectMalformedKindsBoundsAndPhysicalFields) {
  for (llvm::StringRef source :
       {"#ac.source_domain<{}>", "#ac.source_domain<{kind = 1 : i8}>",
        "#ac.source_domain<{kind = \"record\"}>",
        "#ac.source_domain<{kind = \"bool\", storage = i1}>",
        "#ac.source_domain<{kind = \"bool\", lower = #ac.math_int<0>}>",
        "#ac.source_domain<{kind = \"integer\", lower = #ac.math_int<0>}>",
        "#ac.source_domain<{kind = \"integer\", lower = 0 : i64, upper = "
        "#ac.math_int<2>}>",
        "#ac.source_domain<{kind = \"integer\", lower = #ac.math_int<0>, upper "
        "= 2 : i64}>"})
    rejects(source);
  for (auto [lower, upper] :
       {std::pair{"0", "0"}, std::pair{"7", "-2"},
        std::pair{"18446744073709551617", "18446744073709551616"}})
    rejects(integerDomain(lower, upper));
  for (llvm::StringRef field :
       {"storage = i64", "signedness = \"signed\"",
        "interpretation = \"unsigned\"", "extra = unit"})
    rejects(replace(integerDomain("0", "256"), "kind = \"integer\",",
                    "kind = \"integer\", " + field.str() + ","));
}

} // namespace
} // namespace acir::ac
