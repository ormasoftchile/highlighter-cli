// selector_tests — parser unit tests (no desktop required).
#include "selector.h"

#include <print>

using namespace hl;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string& name) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::println("FAIL  {}", name);
    }
}

void check_error(const Result<Selector>& result, const std::string& name) {
    ++g_checks;
    if (result.has_value()) {
        ++g_failures;
        std::println("FAIL  {} (expected a parse error, got a selector)", name);
    } else if (result.error().code != ExitCode::BadArgs) {
        ++g_failures;
        std::println("FAIL  {} (expected ExitCode::BadArgs, got message '{}')", name,
                     result.error().message);
    }
}

} // namespace

int main() {
    // #id shorthand -> AutomationId=
    {
        auto sel = parse_selector("#workbench.parts.panel");
        check(sel.has_value(), "#id parses");
        check(sel->steps.size() == 1, "#id single step");
        check(sel->steps[0].predicates.size() == 1, "#id single predicate");
        check(sel->steps[0].predicates[0].property == PropId::AutomationId, "#id property");
        check(sel->steps[0].predicates[0].value.string_value == L"workbench.parts.panel",
              "#id value keeps dots");
        check(!sel->steps[0].index.has_value(), "#id no index");
        check(!sel->steps[0].direct_child, "#id step is a root step");
    }

    // && = property AND on the same element
    {
        auto sel = parse_selector("ControlType=Pane && AutomationId=foo");
        check(sel.has_value(), "&& parses");
        check(sel->steps.size() == 1, "&& single step");
        check(sel->steps[0].predicates.size() == 2, "&& two predicates");
        check(sel->steps[0].predicates[0].property == PropId::ControlType, "&& first property");
        check(sel->steps[0].predicates[0].value.kind == Value::Kind::Int, "&& ControlType is int");
        check(sel->steps[0].predicates[0].value.int_value == 50033, "&& Pane resolves to 50033");
        check(sel->steps[0].predicates[1].property == PropId::AutomationId, "&& second property");
    }

    // whitespace = descendant combinator between compounds
    {
        auto sel = parse_selector("Name=Terminal ControlType=Edit");
        check(sel.has_value(), "descendant parses");
        check(sel->steps.size() == 2, "descendant two steps");
        check(!sel->steps[1].direct_child, "descendant relation is not direct child");
        check(sel->steps[0].predicates[0].property == PropId::Name, "descendant step 0 property");
        check(sel->steps[1].predicates[0].property == PropId::ControlType,
              "descendant step 1 property");
    }

    // > = direct child
    {
        auto sel = parse_selector("ControlType=Pane > ControlType=Edit");
        check(sel.has_value(), "child parses");
        check(sel->steps.size() == 2, "child two steps");
        check(sel->steps[1].direct_child, "child relation");
        check(!sel->steps[0].direct_child, "first step never a child relation");
    }

    // [n] 1-based index
    {
        auto sel = parse_selector("ControlType=List[2]");
        check(sel.has_value(), "index parses");
        check(sel->steps.size() == 1, "index single step");
        check(sel->steps[0].index.has_value() && *sel->steps[0].index == 2, "index is 2");
    }
    {
        auto sel = parse_selector("Name=Foo [2]");
        check(sel.has_value() && sel->steps.size() == 1 && sel->steps[0].index &&
                  *sel->steps[0].index == 2,
              "index may follow whitespace");
    }
    {
        auto sel = parse_selector("Pane Edit[2]");
        check(sel.has_value() && sel->steps.size() == 2 && sel->steps[1].index &&
                  *sel->steps[1].index == 2,
              "index attaches to the last step of a chain");
    }

    // ~= substring
    {
        auto sel = parse_selector("Name~=Terminal");
        check(sel.has_value(), "~= parses");
        check(sel->steps[0].predicates[0].op == MatchOp::Contains, "~= is Contains");
    }

    // quoted values
    {
        auto sel = parse_selector("Name=\"Some Panel\" > ClassName=Foo_Bar");
        check(sel.has_value(), "quoted parses");
        check(sel->steps.size() == 2, "quoted two steps");
        check(sel->steps[0].predicates[0].value.string_value == L"Some Panel", "quoted value");
        check(sel->steps[1].direct_child, "quoted chain uses child relation");
        check(sel->steps[1].predicates[0].value.string_value == L"Foo_Bar", "bare class value");
    }
    {
        auto sel = parse_selector("Name='it\\'s'");
        check(sel.has_value() && sel->steps[0].predicates[0].value.string_value == L"it's",
              "single quoted value with escape");
    }

    // bare identifier = ControlType shorthand
    {
        auto sel = parse_selector("Pane > Edit");
        check(sel.has_value(), "bare type parses");
        check(sel->steps[0].predicates[0].property == PropId::ControlType, "bare type property");
        check(sel->steps[0].predicates[0].value.int_value == 50033, "bare Pane id");
        check(sel->steps[1].predicates[0].value.int_value == 50004, "bare Edit id");
        check(sel->steps[1].direct_child, "bare chain child relation");
    }

    // booleans and numeric ControlType ids
    {
        auto sel = parse_selector("IsEnabled=true && IsOffscreen=false");
        check(sel.has_value(), "bools parse");
        check(sel->steps[0].predicates[0].value.kind == Value::Kind::Bool, "bool kind");
        check(sel->steps[0].predicates[0].value.int_value != 0, "true maps to VARIANT_TRUE");
        check(sel->steps[0].predicates[1].value.int_value == 0, "false maps to 0");
    }
    {
        auto sel = parse_selector("ControlType=50004");
        check(sel.has_value() && sel->steps[0].predicates[0].value.int_value == 50004,
              "numeric ControlType id");
    }
    {
        auto bad = parse_selector("ControlType=Nope");
        check_error(bad, "unknown ControlType name is a bad-arguments error");
    }

    // case-insensitive property names and values
    {
        auto sel = parse_selector("automationid=Foo && CONTROLTYPE=pane");
        check(sel.has_value() && sel->steps[0].predicates[0].property == PropId::AutomationId &&
                  sel->steps[0].predicates[1].value.int_value == 50033,
              "property names and ControlType names are case-insensitive");
    }

    // errors
    check_error(parse_selector(""), "empty selector");
    check_error(parse_selector("   "), "whitespace-only selector");
    check_error(parse_selector("Foo=1"), "unknown property");
    check_error(parse_selector("IsEnabled=maybe"), "bad boolean");
    check_error(parse_selector("ControlType=List[0]"), "zero index");
    check_error(parse_selector("ControlType=List[2][3]"), "two indexes");
    check_error(parse_selector("Name=Foo &&"), "&& without rhs");
    check_error(parse_selector("Name=Foo >"), "child combinator without rhs");
    check_error(parse_selector("#"), "bare hash");
    check_error(parse_selector("Name=\"unterminated"), "unterminated quote");
    check_error(parse_selector("Name=Foo @ Bar"), "stray character");
    check_error(parse_selector("Name~=true && IsEnabled~=true"), "~= on bool");
    check_error(parse_selector("ControlType~=Ed"), "~= on ControlType");

    // control type table sanity
    check(control_type_id(L"Button") == 50000, "Button id");
    check(control_type_id(L"button") == 50000, "Button id case-insensitive");
    check(control_type_id(L"Nope") == 0, "unknown control type id is 0");
    check(std::wstring_view(control_type_name(50033)) == L"Pane", "control type name lookup");

    // diagnostics formatting
    {
        auto sel = parse_selector("ControlType=List[2]");
        std::string described = describe_step(sel->steps[0], 0);
        check(described.find("ControlType=List") != std::string::npos,
              "describe_step mentions the control type");
        check(described.find("index 2") != std::string::npos, "describe_step mentions the index");
    }

    std::println("selector_tests: {} checks, {} failures", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
