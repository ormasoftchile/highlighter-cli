// selector.h — the CSS-like locator subset, parsed into a condition tree.
//
// Grammar (see README "Locator language"):
//
//   selector  := compound ( relation compound )*
//   relation  := ws* '>' ws*        direct child of the previous compound
//              | ws+               descendant of the previous compound
//   compound  := simple ( ws* '&&' ws* simple )*   ('&&' = AND on the same element)
//              compound? '[' index ']'            (1-based index into matches)
//   simple    := '#' ident                       shorthand for AutomationId=ident
//              | prop ( '=' | '~=' ) value       property match
//              | ident                           shorthand for ControlType=ident
//   value     := '"' ... '"' | "'" ... "'" | bare
//
// Property names (case-insensitive): AutomationId, Name, ClassName, ControlType,
// LocalizedControlType, IsEnabled, IsOffscreen.
#pragma once

#include "common.h"

#include <optional>
#include <string>
#include <vector>

namespace hl {

enum class PropId {
    AutomationId,
    Name,
    ClassName,
    ControlType,
    LocalizedControlType,
    IsEnabled,
    IsOffscreen,
};

enum class MatchOp {
    Equals,   // full-string equality (case-insensitive for strings)
    Contains, // substring match ('~='), string properties only
};

struct Value {
    enum class Kind { String, Int, Bool };
    Kind kind = Kind::String;
    std::wstring string_value;
    int int_value = 0;

    static Value string(std::wstring s) {
        Value v;
        v.kind = Kind::String;
        v.string_value = std::move(s);
        return v;
    }
    static Value integer(int i) {
        Value v;
        v.kind = Kind::Int;
        v.int_value = i;
        return v;
    }
    static Value boolean(bool b) {
        Value v;
        v.kind = Kind::Bool;
        v.int_value = b ? -1 : 0; // VARIANT_TRUE = -1
        return v;
    }
};

struct Predicate {
    PropId property = PropId::Name;
    MatchOp op = MatchOp::Equals;
    Value value;
};

struct Step {
    std::vector<Predicate> predicates;
    std::optional<size_t> index; // 1-based; selects among the step's matches in tree order
    bool direct_child = false;   // relation to the previous step (default: descendant)
};

struct Selector {
    std::vector<Step> steps;
    std::string source; // original text, for diagnostics
};

// Parses the selector subset. Bad grammar / unknown properties / bad values
// produce ExitCode::BadArgs errors.
Result<Selector> parse_selector(std::string_view source);

// Human-readable single-line description used in diagnostics, e.g.
//   [0] descendant: ControlType=List, index 2
std::string describe_step(const Step& step, size_t zero_based_index);

// Returns the canonical property name (used in probe JSON / diagnostics).
const char* property_name(PropId property);

// ControlType name -> UIA control type id (0 when unknown). Accepts both the
// PascalCase UIA names ("Button") and numeric ids (handled by the parser).
int control_type_id(std::wstring_view name);
const wchar_t* control_type_name(int id);

} // namespace hl
