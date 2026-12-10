"""Public ordinary-def helper, signature, and registration boundaries."""

PRELUDE = "from pycircuit import module, rule, struct, u1, u2, u8, bits, table\nfrom typing import Annotated\n"


def design(helper, expression="helper(value)", extra="", value_type="u8"):
    return (
        PRELUDE
        + extra
        + helper
        + f"""\n@struct
class Result:
    value: u8
@module
def Top(value: {value_type}) -> Result:
    return Result(value={expression})
"""
    )


def admission_cases():
    cases = []

    def add(name, text, categories, *, stage="acir"):
        cases.append({"name": name, "text": text, "categories": categories, "stage": stage})

    identity = "def helper(value: u8) -> u8:\n    return value\n"
    for name, expression, categories in (
        (
            "keyword_actual",
            "helper(value=value)",
            ("keyword", "positional", "signature"),
        ),
        ("missing_actual", "helper()", ("arity", "argument", "formal")),
        ("extra_actual", "helper(value, value)", ("arity", "argument", "formal")),
        ("unknown_actual_first", "helper(left_missing)", ("left_missing",)),
    ):
        add(name, design(identity, expression), categories)
    pair = "def helper(left: u8, right: u8) -> u8:\n    return left ^ right\n"
    add(
        "left_to_right_actuals",
        design(pair, "helper(left_missing, right_missing)"),
        ("left_missing",),
    )
    # Each actual is evaluated and bound before the next actual. The first
    # source-kind mismatch must precede a later actual name error.
    add(
        "binding_before_later_actual",
        design(pair, "helper(256, right_missing)"),
        ("range", "fit", "width", "formal", "bound"),
    )





    add("integer_range_does_not_fit", design(identity, value_type="Annotated[int, range(1 << 9)]"), ("range", "fit", "width", "bound", "type"))
    add("boolean_actual_width", design(identity, "helper(True)"), ("type mismatch", "width", "type"))
    add("boolean_source_width", design(identity, value_type="bool"), ("type mismatch", "width", "type"))
    for name, signature in (
        ("unannotated_formal", "value"),
        ("integer_formal_with_fixed_actual", "value: Annotated[int, range(1 << 8)]"),
        ("boolean_formal_with_fixed_actual", "value: bool"),
        ("default_formal", "value: u8 = 1"),
        ("positional_only", "value: u8, /"),
        ("keyword_only", "*, value: u8"),
        ("variadic", "*value: u8"),
        ("duplicate_formal", "value: u8, value: u8"),
        ("reserved_formal", "pyc_clk: u8"),
    ):
        helper = f"def helper({signature}) -> u8:\n    return value\n"
        text = design(
            helper,
            "helper(value, value)" if name == "duplicate_formal" else "helper(value)",
        )
        add(
            name,
            text,
            (
                ("duplicate", "parameter")
                if name == "duplicate_formal"
                else (
                    "arity",
                    "signature",
                    "formal",
                    "parameter",
                    "annotat",
                    "duplicate",
                    "reserved",
                    "collision",
                    "kind",
                    "type",
                "table",
                )
            ),
        )
    for name, result in (
        ("logical_result", "Annotated[int, range(1 << 8)]"),
        ("boolean_result", "bool"),
    ):
        add(
            name,
            design(identity.replace("-> u8", "-> " + result)),
            ("result", "signature", "fixed", "width", "annotat"),
        )
    add(
        "shadowed_width_alias",
        design(identity, extra="u8 = 8\n"),
        ("shadow", "fixed", "annotat", "signature", "type"),
    )
    add(
        "nominal_formal",
        design(
            identity.replace("value: u8", "value: Tag"),
            extra="@struct\nclass Tag:\n    value: u8\n",
        ),
        ("fixed", "signature", "annotat", "formal"),
    )
    add(
        "nominal_actual",
        design(
            identity, value_type="Tag", extra="@struct\nclass Tag:\n    value: u8\n"
        ),
        ("authoritative bits", "provenance", "kind", "type", "formal", "fixed"),
    )
    add(
        "declaration_formal_collision",
        design(identity.replace("value: u8", "Result: u8")),
        ("collision", "formal", "declaration", "binding"),
    )
    for name, body in (
                ("multiple_return", "return value\n    return value"),
        ("conditional_early_return", "if True:\n        return value\n    return value"),
                        ("table_method", "return value.count()"),
        ("intrinsic", "return bits(value)"),
                ("literal_choice", "return 1 if value else 2"),
        ("predicate_arithmetic", "return (value == value) + value"),
        ("caller_capture", "return value + captured"),
        ("effect_dead_arm", "return value if True else print(value)"),
        ("import_statement", "import math\n    return value"),
        ("assert_statement", "assert value\n    return value"),
        ("nested_definition", "def hidden():\n        return value\n    return value"),
    ):
        helper = "def helper(value: u8) -> u8:\n    " + body + "\n"
        text = design(helper)
        if name == "caller_capture":
            text = text.replace(
                "    return Result(value=helper(value))",
                "    captured = value\n    return Result(value=helper(value))",
            )
        add(
            name,
            text,
            ("table value method requires",) if name == "table_method" else (
                "pure",
                "scalar",
                "expression",
                "helper",
                "unsupported",
                "literal",
                "statement",
                "captur",
                "condition",
                "predicate",
                "width",
                "type",
            ),
        )
    add(
        "direct_body_recursion",
        design(identity.replace("return value", "return helper(value)")),
        ("recurs", "cycle", "acyclic"),
    )
    indirect = (
        identity.replace("return value", "return other(value)")
        + "def other(value: u8) -> u8:\n    return helper(value)\n"
    )
    add("indirect_body_recursion", design(indirect), ("recurs", "cycle", "acyclic"))
    add(
        "dead_arm_recursion",
        design(
            identity.replace("return value", "return value if True else helper(value)")
        ),
        ("recurs", "cycle", "acyclic"),
    )
    add(
        "wide_result_literal",
        design(identity.replace("return value", "return 256")),
        ("fit", "width", "range", "literal", "bound"),
    )
    add(
        "wide_right_choice",
        design(
            identity.replace("return value", "return value if value == value else 256")
        ),
        ("fit", "width", "range", "literal", "bound"),
    )
    add(
        "wide_left_choice",
        design(
            identity.replace("return value", "return 256 if value == value else value")
        ),
        ("fit", "width", "range", "literal", "bound"),
    )
    add(
        "caller_shadowed_helper",
        design(identity).replace(
            "    return Result(value=helper(value))",
            "    helper = value\n    return Result(value=helper(value))",
        ),
        ("shadow", "call", "helper"),
    )
    add(
        "query_callback_helper",
        design(
            identity, "value.map(lambda row: helper(row))[0]", value_type="table[3, u8]"
        ),
        ("callback", "helper", "lambda", "expression", "call"),
    )
    # Limits are the published source-invocation ledger contracts, not inferred
    # operation recipes. These sources are small despite exceeding the limits.
    nesting_limit = 128
    add(
        "actual_depth_budget",
        design(
            identity,
            "helper(" * (nesting_limit + 1) + "value" + ")" * (nesting_limit + 1),
        ),
        ("budget", "nesting", "depth"),
    )
    chain = "".join(
        f"def level{i}(value: u8) -> u8:\n    return "
        + (f"level{i + 1}(value)" if i <= nesting_limit else "value")
        + "\n"
        for i in range(nesting_limit + 2)
    )
    add(
        "body_depth_budget",
        design(chain, "level0(value)"),
        ("budget", "nesting", "depth"),
    )
    dag = identity.replace("helper", "level0")
    for i in range(1, 14):
        dag += f"def level{i}(value: u8) -> u8:\n    return level{i - 1}(value) ^ level{i - 1}(value)\n"
    add(
        "expanded_body_budget",
        design(dag, "level13(value)"),
        ("budget", "occurrence", "work", "storage"),
        stage="gfir",
    )
    max_width = 64 * 1048576
    add(
        "width_before_allocation",
        design(identity.replace("u8", f"bits[{max_width + 1}]")),
        ("budget", "width", "storage"),
    )
    # The capture parser accepts this decimal spelling. Its repeated expanded
    # payload cannot fit the published constant-storage cap, so preflight must
    # reject before parsing a wide native literal or checking the u8 result fit.
    magnitude = "9" * 4000
    large_literal = (
        "def wide_literal(value: u8) -> u8:\n    return value + "
        + magnitude
        + "\n"
    )
    large_literal += "def helper(value: u8) -> u8:\n    return wide_literal(value) ^ wide_literal(value)\n"
    add(
        "literal_storage_before_allocation",
        design(large_literal),
        ("budget", "envelope", "storage"),
    )
    cases.extend(named_map_admission_cases())
    cases.extend(ordinary_contract_cases())
    cases.extend(case for case in loop_contract_cases() if not case.get("accepted"))
    cases.extend(aggregate_fact_admission_cases())
    return cases


def named_map_admission_cases():
    cases = []
    identity = "def helper(value: u8) -> u8:\n    return value\n"

    def mapped(
        helper=identity,
        expression="value.map(helper)",
        value_type="table[3, u8]",
        statements="",
    ):
        return (
            PRELUDE
            + helper
            + f"""\n@struct
class Result:
    value: table[3, u8]
@module
def Top(value: {value_type}, other: table[3, u8]) -> Result:
{statements}    return Result(value={expression})
"""
        )

    def add(name, text, categories):
        cases.append(
            {"name": "named_map_" + name, "text": text, "categories": categories}
        )

    add(
        "receiver_width",
        mapped(value_type="table[3, u2]"),
        ("type mismatch", "width", "type"),
    )
    pair = "def helper(left: u8, right: u8) -> u8:\n    return left ^ right\n"
    add(
        "additional_width",
        mapped(pair.replace("right: u8", "right: u2").replace("return left ^ right", "return left"), "value.map(helper, other)"),
        ("type mismatch", "width", "type"),
    )
    add("missing_actual", mapped(pair), ("arity", "argument", "formal", "zero-capture typed scalar helper"))
    add(
        "extra_actual",
        mapped(expression="value.map(helper, other)"),
        ("arity", "argument", "formal", "zero-capture typed scalar helper"),
    )
    add(
        "shape",
        mapped(pair, "other.map(helper, value)", value_type="table[2, u8]"),
        ("shape", "extent", "arity", "argument"),
    )
    add(
        "scalar_actual",
        mapped(pair, "value.map(helper, other[0])"),
        ("table", "shape", "argument"),
    )
    add(
        "actual_order",
        mapped(pair, "value.map(helper, left_missing)"),
        ("left_missing",),
    )
    add(
        "static_closure_before_bad_actual",
        mapped(
            identity.replace("return value", "return helper(value)"),
            "value.map(helper, missing_actual)",
        ),
        ("recurs", "cycle", "acyclic"),
    )
    add(
        "shadowed_callback",
        mapped(statements="    helper = other[0]\n"),
        ("shadow", "call", "helper", "callback"),
    )
    add(
        "free_name",
        mapped(
            identity.replace("return value", "return value ^ captured"),
            statements="    captured = other[0]\n",
        ),
        ("pure", "scalar", "helper", "captur", "expression"),
    )
    for name, body, categories in (
        ("recursion", "helper(value)", ("recurs", "cycle", "acyclic")),
        (
            "dead_recursion",
            "value if True else helper(value)",
            ("recurs", "cycle", "acyclic"),
        ),
        (
            "dead_effect",
            "value if True else print(value)",
            ("pure", "scalar", "helper", "expression", "unsupported"),
        ),
        ("overflow_literal", "256", ("fit", "width", "range", "literal", "bound")),
    ):
        add(
            name, mapped(identity.replace("return value", "return " + body)), categories
        )
    indirect = identity.replace("return value", "return other_helper(value)")
    indirect += "def other_helper(value: u8) -> u8:\n    return helper(value)\n"
    add("indirect_recursion", mapped(indirect), ("recurs", "cycle", "acyclic"))
    add(
        "default",
        mapped(identity.replace("value: u8", "value: u8 = 1")),
        ("signature", "formal", "parameter", "default"),
    )
    add(
        "formal_collision",
        mapped(identity.replace("value: u8", "Result: u8")),
        ("collision", "formal", "declaration", "binding"),
    )
    add(
        "lambda_helper",
        mapped(expression="value.map(lambda row: helper(row))"),
        ("callback", "helper", "lambda", "expression", "call"),
    )
    # A fitting lane constant cannot grant a narrower generic callback formal.
    add(
        "closed_lane_authority",
        mapped(
            identity.replace("value: u8", "value: u2")
            + "def zero(value: u8) -> u8:\n    return 0\n",
            statements="    zeros = value.map(zero)\n",
            expression="zeros.map(helper)",
        ),
        ("type mismatch", "width", "type"),
    )
    add(
        "first_template_width_budget",
        mapped(identity.replace("u8", "bits[67108865]")),
        ("budget", "width", "storage"),
    )
    dag = identity.replace("helper", "level0")
    for i in range(1, 14):
        dag += f"def level{i}(value: u8) -> u8:\n    return level{i - 1}(value) ^ level{i - 1}(value)\n"
    add(
        "first_template_occurrence_budget",
        mapped(dag, "value.map(level13)"),
        ("budget", "occurrence", "work", "storage"),
    )
    # Each independent map fits; row work and retained planes share one ledger.
    bump = identity.replace("return value", "return value + 1")
    add(
        "shared_row_budget",
        mapped(
            bump,
            value_type="table[65536, u8]",
            statements="".join(
                f"    mapped{i} = value.map(helper)\n" for i in range(32)
            ),
        ),
        ("budget", "work", "storage", "payload", "envelope"),
    )
    for case in cases:
        actual = {
            "named_map_receiver_width": 0,
            "named_map_additional_width": 1,
            "named_map_closed_lane_authority": 0,
        }.get(case["name"])
        if actual is not None:
            case["diagnostic_actual"] = actual
    return cases


def positive_controls():
    identity = "def helper(value: u8) -> u8:\n    return value\n"
    depth = 32
    controls = [{"name": "finite_actual_depth", "text": design(identity, "helper(" * depth + "value" + ")" * depth)}]
    for name, body in (("helper_slice_widening", "return value[:4]"), ("helper_locals", "temporary = value\n    annotated: u8 = temporary + 1\n    return annotated"), ("helper_division", "return value // 2"), ("helper_shift", "return value << 1"), ("helper_literal_tree", "return 1 + 2")):
        controls.append({"name": name, "text": design(identity.replace("return value", body))})
    for name, width in (("helper_computed_width", "bits[4 + 4]"), ("helper_shift_width", "bits[1 << 3]")):
        controls.append({"name": name, "text": design(identity.replace("-> u8", "-> " + width))})
    controls.append({"name": "helper_struct_none_snapshot", "text": PRELUDE + "@struct\nclass Pair:\n    left: u8\n    right: u8\ndef rebuild(value: Pair) -> Pair:\n    copied = Pair(left=value.right, right=value.left)\n    return copied\ndef consume(value: u8) -> None:\n    temporary: u8 = value + 1\n    return\n@module\ndef Top(value: u8) -> Pair:\n    captured = value + 1\n    def helper(arg: u8) -> u8:\n        return arg ^ captured\n    captured = value + 2\n    consume(value)\n    return rebuild(Pair(left=helper(value), right=value))\n"})
    controls.append({"name": "pure_autonomous_once", "text": PRELUDE + "@struct\nclass Result:\n    value: u8\n@rule\ndef autonomous(value: u8) -> u8:\n    return value + 1\n@module\ndef Top(value: u8) -> Result:\n    selected = autonomous(value)\n    return Result(value=selected)\n"})
    for name, expression, actual in (("fitting_literal_actual", "helper(0)", "u8"), ("fixed_widening_actual", "helper(value)", "u2"), ("count_widening_actual", "helper(value.count())", "table[3, u1]"), ("finite_integer_actual", "helper(value)", "Annotated[int, range(1 << 8)]")):
        controls.append({"name": name, "text": design(identity, expression, value_type=actual)})
    controls.append({"name": "boolean_to_fixed_one_bit", "text": design(identity.replace("value: u8", "value: u1").replace("-> u8", "-> u1"), value_type="bool")})
    for name, body in (
        ("helper_literal_loop", "for index in range(3):\n        delta: u8 = index\n        value = value + delta\n    return value"),
        ("helper_sequential_loops", "for index in range(2):\n        value = value + 1\n    for other in range(3):\n        delta: u8 = other\n        value = value ^ delta\n    return value"),
        ("helper_branch_loop", "if value == 0:\n        for index in range(2):\n            value = value + 1\n    else:\n        for index in range(1):\n            value = value ^ 1\n    return value"),
        ("helper_zero_trip_existing_binder", "index: u8 = value\n    for index in range(0):\n        index = index + 1\n    return index"),
    ):
        controls.append({"name": name, "text": design(identity.replace("return value", body))})
    controls.extend(aggregate_fact_controls())
    controls.extend(case for case in loop_contract_cases() if case.get("accepted"))
    # Repeated calls register distinct transactions under the current Rule
    # contract. Retain the old rejection fixture as an acceptance/count oracle.
    controls.append({
        "name": "duplicate_autonomous_registration",
        "text": PRELUDE + "@rule\ndef helper(value: u8) -> u8:\n    return value\n@struct\nclass Result:\n    value: u8\n@module\ndef Top(value: u8) -> Result:\n    first = helper(value)\n    second = helper(value)\n    return Result(value=first)\n",
        "expected_source_rules": 2,
        "expected_gfir_rules": 2,
    })
    return controls


def aggregate_fact_controls():
    return [
        {
            "name": "aggregate_scalar_nests_preserve_projected_kinds_and_ranges",
            "text": PRELUDE + """@struct
class Packet:
    word: u8
    lanes: table[3, u8]
def bump(value: u8) -> u8:
    return value + 1
def number(value: Annotated[int, range(1 << 1)]) -> Annotated[int, range(1 << 1)]:
    return value
def truth(value: bool) -> bool:
    return value
def pack(value: u8, flag: bool, index: Annotated[int, range(1 << 1)], lanes: table[3, u8]) -> Packet:
    advanced = bump(value)
    selected = lanes[number(index)] if truth(flag) else advanced
    return Packet(word=selected, lanes=lanes)
def relay(value: Packet) -> Packet:
    return value
def consume(value: u8, flag: bool, index: Annotated[int, range(1 << 1)], lanes: table[3, u8]) -> u8:
    packet = relay(pack(value, flag, index, lanes))
    lane: u8 = packet.lanes[number(index)]
    nibble: bits[4] = packet.word[:4]
    widened: u8 = nibble
    return lane + widened if truth(flag) else packet.word
@module
def Top(value: u8, flag: bool, index: Annotated[int, range(1 << 1)], lanes: table[3, u8]) -> Packet:
    packet = relay(pack(value, flag, index, lanes))
    selected = consume(value, truth(flag), number(index), packet.lanes)
    return Packet(word=selected, lanes=packet.lanes)
""",
        },
        {
            "name": "table_return_update_then_index_projection_and_arithmetic",
            "text": PRELUDE + """@struct
class Cell:
    word: u8
def edited(values: table[3, Cell]) -> table[3, Cell]:
    candidate = values
    candidate[1].word = candidate[2].word + 1
    return candidate
def alias(values: table[3, Cell]) -> table[3, Cell]:
    return values
def widen(value: bits[4]) -> u8:
    return value
@module
def Top(values: table[3, Cell], index: u1) -> u8:
    returned = alias(edited(values))
    selected = returned[index].word
    widened = widen(returned[2].word[:4])
    return selected + widened
""",
        },
        {
            "name": "scalar_helper_internal_comparison_refines_table_index",
            "text": PRELUDE + """def selected(value: u8, lanes: table[3, u8]) -> u8:
    index = value if value < 3 else 0
    return lanes[index]
@module
def Top(value: u8, lanes: table[3, u8]) -> u8:
    return selected(value, lanes)
""",
        },
    ]


def aggregate_fact_admission_cases():
    prefix = PRELUDE + """@struct
class Packet:
    word: u8
def relay(value: Packet) -> Packet:
    return value
def integer(value: Annotated[int, range(1 << 1)]) -> u8:
    return value
def boolean(value: bool) -> u8:
    return 1 if value else 0
def predicate(packet: Packet, value: bool) -> bool:
    return value if packet.word == 0 else value
def number(packet: Packet, value: Annotated[int, range(1 << 1)]) -> Annotated[int, range(1 << 1)]:
    return value
"""
    cases = []
    for name, expression in (
        ("aggregate_boolean_cannot_bind_integer", "integer(predicate(packet, flag))"),
        ("aggregate_integer_cannot_bind_boolean", "boolean(number(packet, index))"),
    ):
        cases.append({
            "name": name,
            "text": prefix + """@module
def Top(flag: bool, index: Annotated[int, range(1 << 1)]) -> u8:
    packet = relay(Packet(word=0))
    return """ + expression + "\n",
            "categories": ("kind", "boolean", "integer"),
        })
    cases.append({
        "name": "aggregate_return_does_not_narrow_unchecked_table_index",
        "text": PRELUDE + """@struct
class Packet:
    index: u2
def relay(value: Packet) -> Packet:
    return value
@module
def Top(index: u2, lanes: table[3, u8]) -> u8:
    packet = relay(Packet(index=index))
    return lanes[packet.index]
""",
        "categories": ("index", "range", "bound"),
    })
    return cases


def ordinary_contract_cases():
    identity = "def helper(value: u8) -> u8:\n    return value\n"
    legacy = "@rule\ndef helper(value: u8) -> u8:\n    return value\n"
    rows = [
        ("legacy_rule_expression", design(legacy), ("rule", "registration", "statement")),
        ("legacy_rule_in_helper", design(legacy.replace("helper", "legacy") + identity.replace("return value", "return legacy(value)")), ("rule", "helper", "pure")),
        ("legacy_rule_callback", design(legacy, "value.map(helper)[0]", value_type="table[3, u8]"), ("rule", "helper", "callback")),
        ("helper_missing_return_annotation", design(identity.replace(" -> u8", "")), ("return", "annotat", "helper")),
        ("helper_module_allocation", design(identity.replace("return value", "allocated = Child(value)\n    return allocated"), extra="@module\ndef Child(value: u8) -> u8:\n    return value\n"), ("module", "alloc", "helper", "pure")),
        ("helper_from_caller_local_definition", PRELUDE + "@struct\nclass Result:\n    value: u8\n@module\ndef Top(value: u8) -> Result:\n    @rule\n    def run() -> Result:\n        def helper(arg: u8) -> u8:\n            return arg\n        return Result(value=helper(value))\n    return run\n", ("helper", "nested", "declaration", "scope")),
        ("implicit_owner_capture", PRELUDE + "@struct\nclass Result:\n    value: u8\n@module\ndef Top(value: u8) -> Result:\n    state: u8 = 0\n    @rule\n    def update():\n        state = value\n    def helper(arg: u8) -> u8:\n        return state\n    return Result(value=helper(value))\n", ("owner", "state", "captur", "helper")),
        ("helper_calls_rule", PRELUDE + "@struct\nclass Result:\n    value: u8\n@module\ndef Top(value: u8) -> Result:\n    @rule\n    def tick() -> u8:\n        return value\n    def helper(arg: u8) -> u8:\n        return tick()\n    return Result(value=helper(value))\n", ("rule", "helper", "pure")),
    ]
    shadow_base = PRELUDE + "@struct\nclass Result:\n    value: u8\n@module\ndef Top(value: u8) -> Result:\n    def add(arg: u8) -> u8:\n        return arg + 1\n    HELPER\n    return Result(value=helper(value))\n"
    for name, helper in (("private_helper_formal_shadow", "def helper(add: u8) -> u8:\n        return add(1)"), ("private_helper_local_shadow", "def helper(arg: u8) -> u8:\n        add = 0\n        return add(1)")):
        rows.append((name, shadow_base.replace("HELPER", helper), ("not callable", "not a callable", "shadow", "cannot be called", "non-callable")))
    return [{"name": name, "text": text, "categories": categories} for name, text, categories in rows]



def loop_contract_cases():
    """The same literal-range contract applies to ordinary pure helpers."""
    rows = []
    identity = "def helper(value: u8) -> u8:\n    return value\n"
    for name, body in (
        ("nested", "for outer in range(1):\n        for inner in range(1):\n            value = value + 1"),
        ("while", "while value:\n        value = value - 1"),
        ("break", "for index in range(2):\n        break"),
        ("continue", "for index in range(2):\n        continue"),
        ("else", "for index in range(2):\n        pass\n    else:\n        value = value + 1"),
        ("early_return", "for index in range(2):\n        return value"),
        ("dynamic_bound", "for index in range(value):\n        value = value + 1"),
        ("range_arity", "for index in range(0, 2):\n        value = value + 1"),
        ("range_local_shadow", "range = value\n    for index in range(2):\n        value = value + 1"),
        ("range_binder_shadow", "for range in range(2):\n        value = value + 1"),
        ("zero_trip_assert", "for index in range(0):\n        assert value"),
        ("zero_trip_print", "for index in range(0):\n        print(value)"),
        ("zero_trip_unknown_call", "for index in range(0):\n        undefined(value)"),
        ("zero_trip_return", "for index in range(0):\n        return value"),
        ("zero_trip_import", "for index in range(0):\n        import math"),
        ("zero_trip_nested", "for index in range(0):\n        for inner in range(0):\n            pass"),
    ):
        text = design(identity.replace("return value", body + "\n    return value"))
        rows.append({"name": "helper_loop_" + name, "text": text,
                     "accepted": name in ("nested", "zero_trip_nested"),
                     "categories": ("bounded", "loop", "for", "range", "pure helper", "unsupported", "unresolved", "unknown")})
    for trips in (0, 1):
        rows.append({"name": f"helper_loop_unbound_binder_{trips}",
            "text": design(identity.replace("return value", f"saved = index\n    for index in range({trips}):\n        pass\n    return saved")),
            "categories": ("index", "unbound", "unknown", "unresolved", "before", "defined")})
    rows.append({"name": "helper_loop_zero_trip_binder_after", "text": design(identity.replace("return value", "for index in range(0):\n        pass\n    return index")), "categories": ("index", "unbound", "unknown", "unresolved", "before", "defined")})
    rows.append({"name": "helper_loop_range_formal_shadow", "text": design("def helper(range: u8) -> u8:\n    value = range\n    for index in range(2):\n        value = value + 1\n    return value\n"), "categories": ("shadow", "range", "callable")})
    rows.append({"name": "helper_loop_range_global_shadow", "text": design(identity.replace("return value", "for index in range(2):\n        value = value + 1\n    return value"), extra="range = 2\n"), "categories": ("shadow", "range", "unsupported")})
    rows.append({"name": "helper_loop_stop_budget", "text": design(identity.replace("return value", "for index in range(1000000):\n        value = value + 1\n    return value")), "categories": ("budget", "occurrence", "work")})
    # Each loop's body is valid, but the single invocation ledger also accounts
    # for their combined expansion. This is deliberately a small source file.
    repeated = "\n    ".join("for index in range(400):\n        value = value + 1" for _ in range(24))
    rows.append({"name": "helper_loop_cumulative_budget", "stage": "final", "text": design(identity.replace("return value", repeated + "\n    return value")), "categories": ("budget", "occurrence", "work", "storage", "slot", "operation")})
    for name, body, extra in (
        ("zero_trip_rule", "for index in range(0):\n        tick(value)", "@rule\ndef tick(value: u8) -> u8:\n    return value\n"),
        ("zero_trip_allocation", "for index in range(0):\n        allocated = Child(value)", "@module\ndef Child(value: u8) -> u8:\n    return value\n"),
    ):
        rows.append({"name": "helper_loop_" + name, "text": design(identity.replace("return value", body + "\n    return value"), extra=extra), "categories": ("pure", "helper", "rule", "alloc", "module")})
    return rows
