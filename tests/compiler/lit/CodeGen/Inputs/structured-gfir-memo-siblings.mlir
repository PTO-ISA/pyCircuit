  gfir.module @Siblings(%ga: !b8, %gb: !b8, %chunk: !b8, %addr: !b1) -> (!Record, !Pair, !b8, !Pair)
      attributes {source_owner = {package = "", path = "siblings.py"}, input_names = ["ga", "gb", "chunk", "addr"], output_names = ["old", "preview", "boundary", "second"], domains = ["default"]} {
    gfir.instance @first of @Top
    gfir.instance @other of @Top
    %old, %preview, %boundary = gfir.call @first(%ga, %gb, %chunk, %addr) : (!b8, !b8, !b8, !b1) -> (!Record, !Pair, !b8)
    %ignored, %second, %other_boundary = gfir.call @other(%gb, %ga, %chunk, %addr) : (!b8, !b8, !b8, !b1) -> (!Record, !Pair, !b8)
    gfir.yield %old, %preview, %boundary, %second : !Record, !Pair, !b8, !Pair
  }
  gfir.root @Siblings kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
