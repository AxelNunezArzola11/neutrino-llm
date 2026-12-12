#pragma once

#include <string>

namespace neutrino_llm {

// Bounded robotics/control JSON GBNF grammar (root = "root").
// Single-space ws and bounded string length prevent degenerate loops and mid-object truncation.
constexpr const char * kControlJsonGrammar = R"gbnf(
root   ::= "{" ws "\"action\":" ws action "," ws "\"speed\":" ws num "," ws "\"reason\":" ws str "}"
action ::= "\"STOP\"" | "\"SLOW\"" | "\"PROCEED\""
num    ::= ("0" | [1-9][0-9]*) ("." [0-9]{1,2})?
str    ::= "\"" [^"\\\n\r]{3,24} "\""
ws     ::= [ ]?
)gbnf";

inline std::string format_json_error(const char * code) {
    return std::string("{\"error\":\"") + (code != nullptr ? code : "unknown") + "\"}\n";
}

// Tracks JSON string/escape/brace depth across streamed token bytes so generation stops
// immediately after emitting the root object's closing '}'.
struct JsonBraceTracker {
    bool in_string = false;
    bool escape = false;
    bool saw_open_brace = false;
    int brace_depth = 0;

    // Returns the number of bytes from [data, data + len) to emit, setting complete = true
    // on the exact byte that closes the root JSON object.
    size_t feed(const char * data, size_t len, bool & complete) {
        complete = false;
        for (size_t i = 0; i < len; ++i) {
            const char c = data[i];
            if (in_string) {
                if (escape) {
                    escape = false;
                } else if (c == '\\') {
                    escape = true;
                } else if (c == '"') {
                    in_string = false;
                }
            } else {
                if (c == '"') {
                    in_string = true;
                } else if (c == '{') {
                    saw_open_brace = true;
                    ++brace_depth;
                } else if (c == '}') {
                    if (brace_depth > 0) {
                        --brace_depth;
                    }
                    if (saw_open_brace && brace_depth == 0) {
                        complete = true;
                        return i + 1;
                    }
                }
            }
        }
        return len;
    }
};

} // namespace neutrino_llm
