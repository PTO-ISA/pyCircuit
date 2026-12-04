"""Use the same record owner under a public wrapper."""

import sys
from pathlib import Path

source = Path(sys.argv[1]).read_text()
source = source.replace("gfir.module @Top(", "gfir.module @Owner(", 1)
prefix = "  gfir.root @Top"
assert source.count(prefix) == 1
owners = source[source.index("  gfir.module @Update(") : source.index(prefix)]
second_owner = owners.replace("@Update", "@UpdateOther").replace(
    "@Owner", "@OwnerOther"
)
wrapper = """  gfir.module @Top(%outer: !b1, %inner: !b1, %index: !b1, %data: !b8, %tag: !b8) -> (!State, !State, !State)
      attributes {source_owner = {package = "", path = "row_write.py"}, input_names = ["outer", "inner", "index", "data", "tag"], output_names = ["old", "second_old", "third_old"], domains = ["default"]} {
    gfir.instance @first of @Owner
    gfir.instance @second of @Owner
    gfir.instance @third of @OwnerOther
    %old = gfir.call @first(%outer, %inner, %index, %data, %tag) : (!b1, !b1, !b1, !b8, !b8) -> !State
    %second_old = gfir.call @second(%inner, %outer, %index, %tag, %data) : (!b1, !b1, !b1, !b8, !b8) -> !State
    %third_old = gfir.call @third(%inner, %outer, %index, %data, %data) : (!b1, !b1, !b1, !b8, !b8) -> !State
    gfir.yield %old, %second_old, %third_old : !State, !State, !State
  }
"""
print(source.replace(prefix, second_owner + wrapper + prefix), end="")
