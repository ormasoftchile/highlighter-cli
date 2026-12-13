#include "selector.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <unordered_map>

namespace hl {
namespace {

struct PropEntry {
    const char* name;
    PropId id;
    bool is_string;
};

constexpr PropEntry kProps[] = {
    {"AutomationId", PropId::AutomationId, true},
    {"Name", PropId::Name, true},
    {"ClassName", PropId::ClassName, true},
    {"ControlType", PropId::ControlType, false},
    {"LocalizedControlType", PropId::LocalizedControlType, true},
    {"IsEnabled", PropId::IsEnabled, false},
    {"IsOffscreen", PropId::IsOffscreen, false},
};

// UIA control type ids (UIA_ControlTypeId) for the common controls.
struct ControlTypeEntry {
    const wchar_t* name;
    int id;
};

constexpr ControlTypeEntry kControlTypes[] = {
    {L"Button", 50000},      {L"Calendar", 50001},    {L"CheckBox", 50002},
    {L"ComboBox", 50003},    {L"Edit", 50004},        {L"Hyperlink", 50005},
    {L"Image", 50006},       {L"ListItem", 50007},    {L"List", 50008},
    {L"Menu", 50009},        {L"MenuBar", 50010},     {L"MenuItem", 50011},
    {L"ProgressBar", 50012}, {L"RadioButton", 50013}, {L"ScrollBar", 50014},
    {L"Slider", 50015},      {L"Spinner", 50016},     {L"StatusBar", 50017},
    {L"Tab", 50018},         {L"TabItem", 50019},     {L"Text", 50020},
    {L"ToolBar", 50021},     {L"ToolTip", 50022},     {L"Tree", 50023},
    {L"TreeItem", 50024},    {L"Custom", 50025},      {L"Group", 50026},
    {L"Thumb", 50027},       {L"DataGrid", 50028},    {L"DataItem", 50029},
    {L"Document", 50030},    {L"SplitButton", 50031}, {L"Window", 50032},
    {L"Pane", 50033},        {L"Header", 50034},      {L"HeaderItem", 50035},
    {L"Table", 50036},       {L"TitleBar", 50037},    {L"Separator", 50038},
    {L"SemanticZoom", 50039},{L"AppBar", 50040},
};

bool iequals(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) {
               return std::towlower(x) == std::towlower(y);
           });
}

bool iequals_ascii(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

class Parser {
public:
    explicit Parser(std::string_view source) : src_(source) {}

    Result<Selector> run() {
        Selector out;
        out.source = std::string(src_);
        if (src_.empty()) return error(ExitCode::BadArgs, "selector is empty");

        Step current;
        bool have_simple = false;

        for (;;) {
            skip_ws();
            if (pos_ >= src_.size()) break;

            char c = src_[pos_];
            if (c == '[') {
                if (!have_simple) return fail("index '[n]' must follow a selector part");
                if (current.index) return fail("selector part has more than one index");
                auto idx = parse_index();
                if (!idx) return error(ExitCode::BadArgs, idx.error().message);
                current.index = *idx;
                continue;
            }

            if (c == '&' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '&') {
                pos_ += 2;
                skip_ws();
                auto simple = parse_simple();
                if (!simple) return error(ExitCode::BadArgs, simple.error().message);
                current.predicates.push_back(*simple);
                have_simple = true;
                continue;
            }

            if (c == '>') {
                ++pos_;
                skip_ws();
                out.steps.push_back(std::move(current));
                current = Step{};
                current.direct_child = true;
                auto simple = parse_simple();
                if (!simple) return error(ExitCode::BadArgs, simple.error().message);
                current.predicates.push_back(*simple);
                have_simple = true;
                continue;
            }

            if (is_bare_start(c)) {
                if (have_simple) {
                    // Whitespace between two selector parts: descendant relation.
                    out.steps.push_back(std::move(current));
                    current = Step{};
                }
                auto simple = parse_simple();
                if (!simple) return error(ExitCode::BadArgs, simple.error().message);
                current.predicates.push_back(*simple);
                have_simple = true;
                continue;
            }

            return fail(std::string("unexpected character '") + c + "'");
        }

        if (!have_simple) return fail("selector does not contain a selector part");
        out.steps.push_back(std::move(current));

        for (size_t i = 0; i < out.steps.size(); ++i) {
            if (i > 0 && out.steps[i].direct_child && out.steps[i].predicates.empty())
                return fail("child combinator '>' is not followed by a selector part");
        }
        return out;
    }

private:
    static bool is_bare_start(char c) {
        return std::isalpha(static_cast<unsigned char>(c)) || c == '#';
    }

    void skip_ws() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t')) ++pos_;
    }

    std::unexpected<Error> fail(const std::string& what) const {
        return error(ExitCode::BadArgs,
                     std::format("selector '{}': {} (at offset {})", src_, what, pos_));
    }

    Result<size_t> parse_index() {
        size_t start = pos_;
        ++pos_; // '['
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_])))
            return fail("expected a 1-based index inside '[' ... ']'");
        size_t value = 0;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            value = value * 10 + static_cast<size_t>(src_[pos_] - '0');
            if (value > 1000000) return fail("index is unreasonably large");
            ++pos_;
        }
        if (pos_ >= src_.size() || src_[pos_] != ']') return fail("missing ']' after index");
        ++pos_; // ']'
        if (value == 0) return fail("index is 1-based, so 0 is not valid");
        (void)start;
        return value;
    }

    std::string parse_ident() {
        size_t start = pos_;
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
                ++pos_;
            else
                break;
        }
        return std::string(src_.substr(start, pos_ - start));
    }

    Result<std::wstring> parse_value() {
        if (pos_ < src_.size() && (src_[pos_] == '"' || src_[pos_] == '\'')) {
            char quote = src_[pos_++];
            std::string raw;
            while (pos_ < src_.size() && src_[pos_] != quote) {
                if (src_[pos_] == '\\' && pos_ + 1 < src_.size()) {
                    ++pos_;
                    raw.push_back(src_[pos_++]);
                } else {
                    raw.push_back(src_[pos_++]);
                }
            }
            if (pos_ >= src_.size()) return fail("unterminated quoted value");
            ++pos_; // closing quote
            return widen(raw);
        }
        size_t start = pos_;
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '&' || c == '>' || c == '[' || c == ']' ||
                c == '"' || c == '\'')
                break;
            ++pos_;
        }
        return widen(std::string(src_.substr(start, pos_ - start)));
    }

    Result<Predicate> parse_simple() {
        if (pos_ < src_.size() && src_[pos_] == '#') {
            ++pos_;
            // AutomationId shorthand; ids may contain dots (VS Code workbench
            // ids such as '#workbench.parts.panel'), so scan bare value chars.
            size_t start = pos_;
            while (pos_ < src_.size()) {
                char c = src_[pos_];
                if (c == ' ' || c == '\t' || c == '&' || c == '>' || c == '[' || c == ']' ||
                    c == '"' || c == '\'')
                    break;
                ++pos_;
            }
            std::string id(src_.substr(start, pos_ - start));
            if (id.empty()) return fail("'#' shorthand requires an identifier, e.g. '#myPane'");
            Predicate p;
            p.property = PropId::AutomationId;
            p.op = MatchOp::Equals;
            p.value = Value::string(widen(id));
            return p;
        }

        std::string name = parse_ident();
        if (name.empty()) return fail("expected a property name");

        if (pos_ < src_.size() && src_[pos_] == '=' ) {
            MatchOp op = MatchOp::Equals;
            ++pos_;
            return finish_predicate(name, op);
        }
        if (pos_ + 1 < src_.size() && src_[pos_] == '~' && src_[pos_ + 1] == '=') {
            pos_ += 2;
            return finish_predicate(name, MatchOp::Contains);
        }

        // Bare identifier: ControlType shorthand ("Pane", "Edit", ...).
        Predicate p;
        p.property = PropId::ControlType;
        p.op = MatchOp::Equals;
        std::wstring wname = widen(name);
        int id = control_type_id(wname);
        if (id == 0) {
            return error(ExitCode::BadArgs,
                         std::format("selector '{}': '{}' is neither a known ControlType name nor "
                                     "a property (use Prop=value, #id or ControlType=Name)",
                                     src_, name));
        }
        p.value = Value::integer(id);
        return p;
    }

    Result<Predicate> finish_predicate(const std::string& name, MatchOp op) {
        const PropEntry* entry = nullptr;
        for (const auto& candidate : kProps) {
            if (iequals_ascii(name, candidate.name)) {
                entry = &candidate;
                break;
            }
        }
        if (!entry) {
            std::string known;
            for (const auto& candidate : kProps) {
                if (!known.empty()) known += ", ";
                known += candidate.name;
            }
            return error(ExitCode::BadArgs,
                         std::format("selector '{}': unknown property '{}' (supported: {})", src_,
                                     name, known));
        }

        auto raw = parse_value();
        if (!raw) return error(ExitCode::BadArgs, raw.error().message);

        Predicate p;
        p.property = entry->id;
        p.op = op;

        if (entry->id == PropId::ControlType) {
            if (op == MatchOp::Contains) {
                return error(ExitCode::BadArgs,
                             "'~=' is not supported on ControlType (it is not a text property)");
            }
            const std::wstring& s = *raw;
            bool numeric = !s.empty() && std::all_of(s.begin(), s.end(), [](wchar_t ch) {
                return ch >= L'0' && ch <= L'9';
            });
            if (numeric) {
                int id = _wtoi(s.c_str());
                if (id <= 0) return error(ExitCode::BadArgs, "ControlType id must be positive");
                p.value = Value::integer(id);
            } else {
                int id = control_type_id(s);
                if (id == 0) {
                    return error(ExitCode::BadArgs,
                                 std::format("unknown ControlType '{}' (use a PascalCase UIA name "
                                             "like 'Button' or its numeric id)",
                                             narrow(s)));
                }
                p.value = Value::integer(id);
            }
            return p;
        }

        if (entry->id == PropId::IsEnabled || entry->id == PropId::IsOffscreen) {
            if (op == MatchOp::Contains) {
                return error(ExitCode::BadArgs,
                             "'~=' is not supported on boolean properties (IsEnabled, IsOffscreen)");
            }
            const std::wstring& s = *raw;
            if (iequals(s, L"true") || iequals(s, L"yes") || s == L"1") {
                p.value = Value::boolean(true);
            } else if (iequals(s, L"false") || iequals(s, L"no") || s == L"0") {
                p.value = Value::boolean(false);
            } else {
                return error(ExitCode::BadArgs,
                             std::format("boolean property '{}' expects true/false, got '{}'",
                                         name, narrow(s)));
            }
            return p;
        }

        // Text property. Empty value is legal (matches an empty string).
        p.value = Value::string(*raw);
        return p;
    }

    std::string_view src_;
    size_t pos_ = 0;
};

} // namespace

Result<Selector> parse_selector(std::string_view source) {
    return Parser(source).run();
}

const char* property_name(PropId property) {
    for (const auto& candidate : kProps)
        if (candidate.id == property) return candidate.name;
    return "Name";
}

int control_type_id(std::wstring_view name) {
    for (const auto& entry : kControlTypes)
        if (iequals(name, entry.name)) return entry.id;
    return 0;
}

const wchar_t* control_type_name(int id) {
    for (const auto& entry : kControlTypes)
        if (entry.id == id) return entry.name;
    return L"Unknown";
}

std::string describe_step(const Step& step, size_t zero_based_index) {
    std::string text = std::format("[{}] {}:", zero_based_index,
                                   step.direct_child ? "child" : "descendant");
    for (size_t i = 0; i < step.predicates.size(); ++i) {
        const Predicate& p = step.predicates[i];
        text += i == 0 ? " " : " && ";
        text += property_name(p.property);
        text += p.op == MatchOp::Contains ? "~=" : "=";
        switch (p.value.kind) {
        case Value::Kind::Int:
            if (p.property == PropId::ControlType)
                text += narrow(control_type_name(p.value.int_value));
            else
                text += std::to_string(p.value.int_value);
            break;
        case Value::Kind::Bool:
            text += p.value.int_value ? "true" : "false";
            break;
        case Value::Kind::String:
            text += narrow(p.value.string_value);
            break;
        }
    }
    if (step.index) text += std::format(" [index {}]", *step.index);
    return text;
}

} // namespace hl
