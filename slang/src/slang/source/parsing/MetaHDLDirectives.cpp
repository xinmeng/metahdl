//------------------------------------------------------------------------------
// MetaHDLDirectives.cpp
// MetaHDL (.mhdl) preprocessor directive support
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/parsing/MetaHDLDirectives.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "slang/diagnostics/PreprocessorDiags.h"
#include "slang/numeric/SVInt.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceManager.h"
#include "slang/util/BumpAllocator.h"

namespace slang::parsing {

using namespace syntax;

namespace {

constexpr double MetaHDLDelta = 0.0001;
constexpr int64_t MetaHDLLoopLimit = 1000000;
constexpr int MaxExpansionDepth = 16;

//------------------------------------------------------------------------------
// Numeric helpers, mirroring the legacy mhdlc vpp/Mfunc.cc semantics.
//------------------------------------------------------------------------------

double roundHalfUp(double value) {
    return std::floor(value + 0.5);
}

int toInt(double value) {
    return (int)roundHalfUp(value);
}

bool isIntegerValue(double value) {
    return std::abs(roundHalfUp(value) - value) <= MetaHDLDelta;
}

/// Formats a value the way mhdlc's print_double() does: integral values print
/// without a fractional part, everything else with six fractional digits.
std::string formatMetaHDLNumber(double value) {
    if (isIntegerValue(value)) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)roundHalfUp(value));
        return buf;
    }

    bool negative = value < 0.0;
    double magnitude = std::fabs(value);
    double integral = std::floor(magnitude);

    char buf[64];
    size_t index = 0;
    if (negative)
        buf[index++] = '-';

    char digits[32];
    size_t digitCount = 0;
    auto whole = (unsigned long long)integral;
    if (whole == 0) {
        digits[digitCount++] = '0';
    }
    else {
        while (whole > 0) {
            digits[digitCount++] = (char)('0' + (whole % 10));
            whole /= 10;
        }
    }
    while (digitCount > 0)
        buf[index++] = digits[--digitCount];

    buf[index++] = '.';

    // Match double2ascii(): add DELTA/1000 before extracting six digits.
    double rem = magnitude - integral + MetaHDLDelta / 1000.0;
    for (int i = 0; i < 6; i++) {
        int digit = (int)(rem * 10.0);
        if (digit > 9)
            digit = 9;
        buf[index++] = (char)('0' + digit);
        rem = rem * 10.0 - digit;
    }
    buf[index] = '\0';
    return buf;
}

//------------------------------------------------------------------------------
// Expression evaluation
//------------------------------------------------------------------------------

using ValueLookup = std::function<std::optional<std::string>(std::string_view)>;

class ExprParser {
public:
    ExprParser(std::string_view text, const ValueLookup& lookup, int depth, std::string& err) :
        text(text), lookup(lookup), depth(depth), err(err) {}

    std::optional<double> parse() {
        auto value = parseExpression(1);
        if (!value)
            return std::nullopt;
        skipSpace();
        if (pos != text.size())
            return fail("unexpected text in expression");
        return value;
    }

private:
    std::optional<double> fail(std::string_view message) {
        if (err.empty())
            err = std::string(message);
        return std::nullopt;
    }

    void skipSpace() {
        while (pos < text.size()) {
            char c = text[pos];
            if (std::isspace((unsigned char)c) || c == '`')
                pos++;
            else
                break;
        }
    }

    bool consume(char c) {
        skipSpace();
        if (pos < text.size() && text[pos] == c) {
            pos++;
            return true;
        }
        return false;
    }

    bool startsWith(std::string_view s) {
        skipSpace();
        return text.substr(pos).starts_with(s);
    }

    std::optional<double> parseExpression(int minPrecedence) {
        auto left = parseUnary();
        if (!left)
            return std::nullopt;

        while (true) {
            skipSpace();
            if (pos >= text.size())
                break;

            std::string_view op;
            int precedence = 0;
            if (startsWith("**")) {
                op = "**";
                precedence = 8;
            }
            else if (startsWith("<<")) {
                op = "<<";
                precedence = 9;
            }
            else if (startsWith(">>")) {
                op = ">>";
                precedence = 9;
            }
            else if (startsWith("<=")) {
                op = "<=";
                precedence = 2;
            }
            else if (startsWith(">=")) {
                op = ">=";
                precedence = 2;
            }
            else if (startsWith("==")) {
                op = "==";
                precedence = 2;
            }
            else if (startsWith("!=")) {
                op = "!=";
                precedence = 2;
            }
            else if (startsWith("&&")) {
                op = "&&";
                precedence = 4;
            }
            else if (startsWith("||")) {
                op = "||";
                precedence = 3;
            }
            else {
                switch (text[pos]) {
                    case '+':
                    case '-':
                        op = text.substr(pos, 1);
                        precedence = 6;
                        break;
                    case '*':
                    case '/':
                    case '%':
                        op = text.substr(pos, 1);
                        precedence = 7;
                        break;
                    case '|':
                    case '&':
                    case '^':
                        op = text.substr(pos, 1);
                        precedence = 10;
                        break;
                    case '<':
                    case '>':
                        op = text.substr(pos, 1);
                        precedence = 1;
                        break;
                    default:
                        break;
                }
            }

            if (precedence == 0 || precedence < minPrecedence)
                break;

            pos += op.size();
            auto right = parseExpression(precedence + 1);
            if (!right)
                return std::nullopt;

            auto result = applyBinary(op, *left, *right);
            if (!result)
                return std::nullopt;
            left = *result;
        }

        return left;
    }

    std::optional<double> parseUnary() {
        skipSpace();
        if (pos < text.size()) {
            char c = text[pos];
            if (c == '+' || c == '-' || c == '!' || c == '~') {
                pos++;
                auto value = parsePrimary();
                if (!value)
                    return std::nullopt;

                switch (c) {
                    case '+':
                        return *value;
                    case '-':
                        return -*value;
                    case '!':
                        return toInt(*value) == 0 ? 1.0 : 0.0;
                    case '~':
                        return (double)(~toInt(*value));
                }
            }
        }
        return parsePrimary();
    }

    std::optional<double> parsePrimary() {
        skipSpace();
        if (pos >= text.size())
            return fail("expected expression");

        char c = text[pos];
        if (c == '(') {
            pos++;
            auto value = parseExpression(1);
            if (!value)
                return std::nullopt;
            if (!consume(')'))
                return fail("expected ')'");
            return value;
        }

        if (std::isdigit((unsigned char)c))
            return parseNumber();

        if (std::isalpha((unsigned char)c) || c == '_' || c == '$') {
            std::string name = parseIdentifier();
            if (peekChar() == '(' && isFunctionName(name)) {
                consume('(');
                return parseFunction(name);
            }
            return resolveValue(name);
        }

        return fail("unexpected character in expression");
    }

    char peekChar() {
        skipSpace();
        return pos < text.size() ? text[pos] : '\0';
    }

    std::string parseIdentifier() {
        size_t start = pos;
        pos++;
        while (pos < text.size()) {
            char c = text[pos];
            if (std::isalnum((unsigned char)c) || c == '_' || c == '$')
                pos++;
            else
                break;
        }
        return std::string(text.substr(start, pos - start));
    }

    std::optional<double> parseNumber() {
        size_t start = pos;
        while (pos < text.size() && (std::isdigit((unsigned char)text[pos]) || text[pos] == '_'))
            pos++;

        if (pos < text.size() && text[pos] == '.' && pos + 1 < text.size() &&
            std::isdigit((unsigned char)text[pos + 1])) {
            pos++;
            while (pos < text.size() &&
                   (std::isdigit((unsigned char)text[pos]) || text[pos] == '_')) {
                pos++;
            }
        }

        std::string digits(text.substr(start, pos - start));
        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());

        char* end = nullptr;
        double value = std::strtod(digits.c_str(), &end);
        if (!end || *end != '\0')
            return fail("invalid numeric literal");
        return value;
    }

    static bool isFunctionName(std::string_view name) {
        return name == "LOG2" || name == "CEIL" || name == "FLOOR" || name == "ROUND" ||
               name == "MAX" || name == "MIN" || name == "ODD" || name == "EVEN" || name == "ABS";
    }

    std::optional<double> parseFunction(const std::string& name) {
        std::vector<double> args;
        while (true) {
            auto arg = parseExpression(1);
            if (!arg)
                return std::nullopt;
            args.push_back(*arg);

            if (consume(','))
                continue;
            break;
        }
        if (!consume(')'))
            return fail("expected ')' after function arguments");

        size_t expected = (name == "MAX" || name == "MIN") ? 2 : 1;
        if (args.size() != expected)
            return fail("wrong number of arguments for " + name);

        double a = args[0];
        if (name == "LOG2") {
            if (a <= 0.0)
                return fail("log2 of value <= 0");
            return std::log(a) / std::log(2.0);
        }
        if (name == "CEIL")
            return std::ceil(a);
        if (name == "FLOOR")
            return std::floor(a);
        if (name == "ROUND")
            return roundHalfUp(a);
        if (name == "ABS")
            return std::fabs(a);
        if (name == "EVEN") {
            if ((int)a == 0)
                return 1.0;
            int i1 = (int)(a / 2.0);
            int i2 = (int)((a - 1.0) / 2.0);
            return i1 == i2 ? 0.0 : 1.0;
        }
        if (name == "ODD") {
            if ((int)a == 0)
                return 0.0;
            int i1 = (int)(a / 2.0);
            int i2 = (int)((a - 1.0) / 2.0);
            return i1 == i2 ? 1.0 : 0.0;
        }
        if (name == "MAX")
            return a > args[1] ? a : args[1];
        if (name == "MIN")
            return a < args[1] ? a : args[1];
        return fail("unknown function " + name);
    }

    std::optional<double> resolveValue(const std::string& name) {
        auto replacement = lookup(name);
        if (!replacement)
            return fail("`" + name + "' is not defined");
        if (depth >= MaxExpansionDepth)
            return fail("macro expansion is too deep");
        ExprParser nested(*replacement, lookup, depth + 1, err);
        return nested.parse();
    }

    std::optional<double> applyBinary(std::string_view op, double left, double right) {
        if (op == "+")
            return left + right;
        if (op == "-")
            return left - right;
        if (op == "*")
            return left * right;
        if (op == "/") {
            if (right == 0.0)
                return fail("division by zero");
            return left / right;
        }
        if (op == "%") {
            int divisor = toInt(right);
            if (divisor == 0)
                return fail("modulo by zero");
            return (double)(toInt(left) % divisor);
        }
        if (op == "**")
            return std::pow(left, right);
        if (op == "&&")
            return (toInt(left) && toInt(right)) ? 1.0 : 0.0;
        if (op == "||")
            return (toInt(left) || toInt(right)) ? 1.0 : 0.0;
        if (op == "&")
            return (double)(toInt(left) & toInt(right));
        if (op == "|")
            return (double)(toInt(left) | toInt(right));
        if (op == "^")
            return (double)(toInt(left) ^ toInt(right));
        if (op == "<<")
            return (double)(toInt(left) << toInt(right));
        if (op == ">>")
            return (double)(toInt(left) >> toInt(right));

        auto compare = [&](auto pred) -> double {
            if (isIntegerValue(left) && isIntegerValue(right))
                return pred(toInt(left), toInt(right)) ? 1.0 : 0.0;
            return pred(left, right) ? 1.0 : 0.0;
        };

        if (op == "<")
            return compare([](auto a, auto b) { return a < b; });
        if (op == ">")
            return compare([](auto a, auto b) { return a > b; });
        if (op == "<=")
            return compare([](auto a, auto b) { return a <= b; });
        if (op == ">=")
            return compare([](auto a, auto b) { return a >= b; });
        if (op == "==")
            return compare([](auto a, auto b) { return a == b; });
        if (op == "!=")
            return compare([](auto a, auto b) { return a != b; });

        return fail("unknown operator " + std::string(op));
    }

    std::string_view text;
    const ValueLookup& lookup;
    int depth;
    std::string& err;
    size_t pos = 0;
};

std::optional<double> evaluateExpression(std::string_view text, const ValueLookup& lookup,
                                         std::string* err) {
    std::string localErr;
    ExprParser parser(text, lookup, 0, localErr);
    auto result = parser.parse();
    if (!result && err)
        *err = localErr;
    return result;
}

bool isPasteCandidate(Token token) {
    switch (token.kind) {
        case TokenKind::Identifier:
        case TokenKind::SystemIdentifier:
        case TokenKind::IntegerLiteral:
        case TokenKind::RealLiteral:
        case TokenKind::TimeLiteral:
        case TokenKind::UnbasedUnsizedLiteral:
            return true;
        default:
            return LexerFacts::isKeyword(token.kind);
    }
}

bool isMetaHDLIfKeyword(Token token) {
    return token.kind == TokenKind::Directive &&
           token.directiveKind() == SyntaxKind::MacroUsage && token.valueText() == "`if";
}

/// Returns the MetaHDL variable name spelled by a token. Plain identifiers and
/// legacy backtick variables (MacroUsage tokens) are both accepted; the result
/// never includes the leading backtick.
std::optional<std::string_view> metaHDLVariableName(const Token& token) {
    if (token.kind == TokenKind::Identifier)
        return token.rawText();

    if (token.kind == TokenKind::Directive &&
        token.directiveKind() == SyntaxKind::MacroUsage) {
        std::string_view text = token.valueText();
        if (text.size() > 1 && text.front() == '`')
            return text.substr(1);
    }

    return std::nullopt;
}

/// Extracts the contents of a parenthesized directive header from a single line.
bool extractParenthesized(std::span<const Token> line, SmallVector<Token>& inner,
                          std::string& err) {
    size_t index = 0;
    if (index >= line.size() || line[index].kind != TokenKind::OpenParenthesis) {
        err = "expected '('";
        return false;
    }

    int depth = 0;
    for (index++; index < line.size(); index++) {
        Token token = line[index];
        if (token.kind == TokenKind::OpenParenthesis) {
            depth++;
        }
        else if (token.kind == TokenKind::CloseParenthesis) {
            if (depth == 0)
                return true;
            depth--;
        }
        inner.push_back(token);
    }

    err = "missing ')'";
    return false;
}

/// Splits the `for header at top-level semicolons into init / cond / step.
bool splitForHeader(std::span<const Token> header, SmallVector<Token>& init,
                    SmallVector<Token>& condition, SmallVector<Token>& step, std::string& err) {
    int depth = 0;
    SmallVector<Token>* current = &init;
    for (Token token : header) {
        switch (token.kind) {
            case TokenKind::OpenParenthesis:
                depth++;
                break;
            case TokenKind::CloseParenthesis:
                depth--;
                break;
            case TokenKind::Semicolon:
                if (depth == 0) {
                    if (current == &init)
                        current = &condition;
                    else if (current == &condition)
                        current = &step;
                    else {
                        err = "too many ';' in for header";
                        return false;
                    }
                    continue;
                }
                break;
            default:
                break;
        }
        current->push_back(token);
    }

    if (current != &step) {
        err = "expected 'init; cond; step' in for header";
        return false;
    }
    return true;
}

struct FileExtent {
    SourceLocation start;
    SourceLocation end;
    bool fromMacro = false;
    bool valid = false;
};

} // namespace

//------------------------------------------------------------------------------
// Public expression API
//------------------------------------------------------------------------------

std::optional<int64_t> evalMetaHDLNumber(std::string_view expr, const MacroMap& macros,
                                         std::string* err) {
    ValueLookup lookup = [&macros](std::string_view name) -> std::optional<std::string> {
        auto it = macros.find(name);
        if (it == macros.end())
            return std::nullopt;
        return it->second;
    };

    auto value = evaluateExpression(expr, lookup, err);
    if (!value)
        return std::nullopt;
    return (int64_t)*value;
}

std::optional<double> evalMetaHDLReal(std::string_view expr, const MacroMap& macros,
                                      std::string* err) {
    ValueLookup lookup = [&macros](std::string_view name) -> std::optional<std::string> {
        auto it = macros.find(name);
        if (it == macros.end())
            return std::nullopt;
        return it->second;
    };

    return evaluateExpression(expr, lookup, err);
}

//------------------------------------------------------------------------------
// State
//------------------------------------------------------------------------------

class Preprocessor::MetaHDLState {
public:
    struct Variable {
        double value = 0.0;
        std::string text;
        SourceLocation definitionLoc;
    };

    // Tokens read ahead from the raw stream that must be handed back.
    SmallVector<Token> rawPushback;
    size_t rawPushbackIndex = 0;

    void pushBack(Token token) {
        if (rawPushbackIndex >= rawPushback.size()) {
            rawPushback.clear();
            rawPushbackIndex = 0;
        }
        rawPushback.push_back(token);
    }

    std::optional<Token> popBack() {
        if (rawPushbackIndex >= rawPushback.size())
            return std::nullopt;
        return rawPushback[rawPushbackIndex++];
    }

    // Expanded values produced by MetaHDL variables, waiting to be replayed.
    SmallVector<Token> expanded;
    size_t expandedIndex = 0;

    void pushExpanded(Token token) {
        if (expandedIndex >= expanded.size()) {
            expanded.clear();
            expandedIndex = 0;
        }
        expanded.push_back(token);
    }

    std::optional<Token> popExpanded() {
        if (expandedIndex >= expanded.size())
            return std::nullopt;
        return expanded[expandedIndex++];
    }

    // MetaHDL numeric variables (`let and loop induction variables).
    flat_hash_map<std::string, Variable> variables;

    // MetaHDL token variables: a `foreach variable keeps its last value after
    // the loop. A value is a token sequence, so it is stored as tokens and
    // expanded back into the stream instead of being folded into a number.
    flat_hash_map<std::string, SmallVector<Token>> tokenVariables;

    // Guard against recursive entry into nextMetaProcessed(); directive
    // parsing pulls tokens through peek()/consume(), which must see the raw
    // stream rather than the paste lookahead.
    bool inProcessed = false;

    // Replay frames for directive bodies. Frames are stacked: the innermost
    // frame is drained first, then popped and the outer frame continues.
    struct Frame {
        enum class Kind { Block, For, While, Switch };
        enum class StepKind { None, Increment, Decrement, AddAssign, SubAssign, Assign };

        Kind kind = Kind::Block;
        SmallVector<Token> body;
        size_t index = 0;
        Token directive;

        // Lexer stack depth of the file that contained the directive. The frame
        // is paused while a deeper source (an `include from the replayed body)
        // is being lexed so that source's text stays in place.
        size_t lexerDepth = 0;

        // Loop state.
        std::string endDirective;
        std::string variableName;
        SmallVector<Token> condition;
        SmallVector<Token> stepExpression;
        StepKind stepKind = StepKind::None;
        uint64_t iterations = 0;
    };

    SmallVector<Frame> frames;

    // One-token lookahead used to implement the `:: paste operator and legacy
    // implicit concatenation of macro expansions.
    bool hasLag = false;
    Token lagToken;
    SourceLocation lagStart;
    SourceLocation lagEnd;
    bool lagPasteable = false;

    SmallVector<Token> outQueue;
    size_t outIndex = 0;

    SmallVector<Token> lookahead;
    size_t lookaheadIndex = 0;

    bool hasPendingOutput() const {
        return hasLag || outIndex < outQueue.size() || lookaheadIndex < lookahead.size();
    }

    void clearLag() {
        hasLag = false;
        lagToken = Token();
        lagStart = SourceLocation();
        lagEnd = SourceLocation();
        lagPasteable = false;
    }
};

Preprocessor::MetaHDLState& Preprocessor::metaHDLState() {
    if (!metaState)
        metaState = std::make_shared<MetaHDLState>();
    return *metaState;
}

//------------------------------------------------------------------------------
// Dialect detection
//------------------------------------------------------------------------------

bool Preprocessor::isMetaHDLBuffer() const {
    if (lexerStack.empty())
        return false;

    BufferID buffer = lexerStack.back()->getBufferId();
    if (!buffer)
        return false;

    if (metaBufferCache == buffer)
        return metaBufferCacheResult;

    bool result = isMetaHDLBufferName(buffer);
    metaBufferCache = buffer;
    metaBufferCacheResult = result;
    return result;
}

bool Preprocessor::isMetaHDLBufferName(BufferID buffer) const {
    if (!buffer)
        return false;

    bool result = false;
    auto& path = sourceManager.getFullPath(buffer);
    if (!path.empty())
        result = path.string().ends_with(".mhdl");

    if (!result) {
        // In-memory buffers only carry a synthesized path; allow the dialect
        // to be selected by the display name supplied via pushSource().
        std::string_view rawName = sourceManager.getRawFileName(buffer);
        if (rawName.empty() || rawName.front() == '<') {
            std::string_view name = sourceManager.getFileName(SourceLocation(buffer, 0));
            result = name.ends_with(".mhdl");
        }
    }

    return result;
}

bool Preprocessor::isMetaHDLAtLineStart(Token token) const {
    if (!token.isOnSameLine())
        return true;

    if (!sourceManager.isFileLoc(token.location()))
        return false;

    std::string_view text = sourceManager.getSourceText(token.location().buffer());
    size_t offset = token.location().offset();
    if (offset > text.size())
        return false;

    while (offset > 0) {
        char c = text[offset - 1];
        if (c == '\n' || c == '\r')
            break;
        if (c != ' ' && c != '\t')
            return false;
        offset--;
    }
    return true;
}

//------------------------------------------------------------------------------
// Token stream plumbing
//------------------------------------------------------------------------------

Token Preprocessor::nextProcessed() {
    if (!isMetaHDLBuffer() && (!metaState || !metaState->hasPendingOutput()))
        return nextProcessedCore();

    auto& state = metaHDLState();
    if (state.inProcessed)
        return nextProcessedCore();

    state.inProcessed = true;
    Token result = nextMetaProcessed();
    state.inProcessed = false;
    return result;
}

bool Preprocessor::nextMetaHDLPushedToken(Token& token) {
    auto& state = metaHDLState();

    if (auto expandedToken = state.popExpanded()) {
        token = *expandedToken;
        return true;
    }

    if (auto pushed = state.popBack()) {
        token = *pushed;
        return true;
    }

    return false;
}

bool Preprocessor::nextMetaHDLToken(Token& token) {
    auto& state = metaHDLState();

    // A frame is paused while a deeper source (an `include pushed from the
    // replayed body) is active, so that the included text stays in place.
    if (!state.frames.empty() && state.frames.back().lexerDepth < lexerStack.size())
        return false;

    while (!state.frames.empty()) {
        auto& frame = state.frames.back();
        if (frame.index < frame.body.size()) {
            token = frame.body[frame.index++];
            return true;
        }

        if (frame.kind == MetaHDLState::Frame::Kind::Block ||
            frame.kind == MetaHDLState::Frame::Kind::Switch) {
            state.frames.pop_back();
            continue;
        }

        if (!advanceMetaHDLLoop(state.frames.size() - 1)) {
            state.frames.pop_back();
            continue;
        }
    }

    return false;
}

Token Preprocessor::nextMetaProcessed() {
    auto& state = metaHDLState();

    auto takeToken = [&]() -> Token {
        if (state.lookaheadIndex < state.lookahead.size())
            return state.lookahead[state.lookaheadIndex++];
        state.lookahead.clear();
        state.lookaheadIndex = 0;
        return nextProcessedCore();
    };

    auto fileExtentOf = [&](Token token) -> FileExtent {
        FileExtent extent;
        if (sourceManager.isMacroLoc(token.location())) {
            SourceRange range = sourceManager.getExpansionRange(token.location());
            int depth = 0;
            while (range.start().valid() && sourceManager.isMacroLoc(range.start()) &&
                   depth++ < MaxExpansionDepth) {
                range = sourceManager.getExpansionRange(range.start());
            }
            extent.start = range.start();
            extent.end = range.end();
            extent.fromMacro = true;
            extent.valid = true;
            return extent;
        }

        if (sourceManager.isFileLoc(token.location())) {
            extent.start = token.location();
            extent.end = token.location() + token.rawText().size();
            extent.fromMacro = false;
            extent.valid = true;
        }
        return extent;
    };

    // `\::` is the escaped spelling of a literal `::`. The lexer hands it to
    // us as a DoubleColon token, so recover the escape from the source text:
    // it must survive the concatenation separator removal below.
    auto isEscapedColon = [&](const Token& colon) {
        SourceLocation loc = colon.location();
        if (sourceManager.isMacroLoc(loc))
            loc = sourceManager.getFullyOriginalLoc(loc);
        if (!sourceManager.isFileLoc(loc))
            return false;
        std::string_view text = sourceManager.getSourceText(loc.buffer());
        return loc.offset() < text.size() && text[loc.offset()] == '\\';
    };

    // The legacy `::` separator removal is a MetaHDL dialect rule only; a
    // SystemVerilog file pulled into the token stream by an `include keeps its
    // scope separators. Replayed loop bodies carry their original .mhdl file
    // location, so this also recognizes them.
    auto isMetaHDLColon = [&](const Token& colon) {
        SourceLocation loc = colon.location();
        if (sourceManager.isMacroLoc(loc))
            loc = sourceManager.getFullyOriginalLoc(loc);
        return loc.valid() && isMetaHDLBufferName(loc.buffer());
    };

    // Appends @a right to the lag token as one spliced token. Returns false
    // when the right-hand token cannot be pasted (or the texts do not
    // lex into a single identifier), leaving the caller to decide what to do
    // with the separator.
    auto pasteWith = [&](const Token& right) {
        auto rightExtent = fileExtentOf(right);
        if (!isPasteCandidate(right) || !rightExtent.valid)
            return false;

        SmallVector<Token> results;
        if (!Lexer::concatenateTokens(alloc, sourceManager, lexerOptions, state.lagToken, right,
                                      results)) {
            return false;
        }

        for (size_t i = 0; i + 1 < results.size(); i++)
            state.outQueue.push_back(results[i]);

        state.lagToken = results.back();
        state.lagEnd = rightExtent.end;
        state.lagPasteable = true;
        return true;
    };

    while (true) {
        if (state.outIndex < state.outQueue.size()) {
            Token result = state.outQueue[state.outIndex++];
            if (state.outIndex == state.outQueue.size()) {
                state.outQueue.clear();
                state.outIndex = 0;
            }
            return result;
        }

        Token token = takeToken();
        if (!state.hasLag) {
            // Legacy mpp spells explicit concatenation as ``; outside a macro
            // definition it is an operator with nothing to splice here.
            if (token.kind == TokenKind::MacroPaste && isMetaHDLColon(token))
                continue;
            if (isPasteCandidate(token)) {
                state.lagToken = token;
                auto extent = fileExtentOf(token);
                state.lagStart = extent.start;
                state.lagEnd = extent.end;
                state.lagPasteable = extent.fromMacro;
                state.hasLag = true;
                continue;
            }
            return token;
        }

        if (token.kind == TokenKind::DoubleColon && state.lagPasteable) {
            Token right = takeToken();

            if (!isMetaHDLColon(token)) {
                // A SystemVerilog scope operator inside a MetaHDL compilation
                // (an `include pulled into the stream) keeps its meaning:
                // paste when the right side allows it, otherwise let `::`
                // through to the parser.
                if (pasteWith(right))
                    continue;

                Token result = state.lagToken;
                state.clearLag();
                state.lookahead.push_back(token);
                state.lookahead.push_back(right);
                return result;
            }

            // The escaped literal separator is not a concatenation separator:
            // emit the left token and hand `::` and the next token back to
            // the normal pipeline unchanged.
            if (isEscapedColon(token)) {
                Token result = state.lagToken;
                state.clearLag();
                state.lookahead.push_back(token);
                state.lookahead.push_back(right);
                return result;
            }

            // An unescaped `::` run acts as a concatenation separator when the
            // token on its left was produced by a macro expansion or an
            // earlier paste (legacy vpp deleted the run). Consume the whole
            // run first so `::::` splices once instead of leaving colons
            // behind. A plain `pkg::name` never reaches this branch because
            // `pkg` is not pasteable, so a SystemVerilog package qualifier
            // keeps its separator.
            while (right.kind == TokenKind::DoubleColon && !isEscapedColon(right))
                right = takeToken();

            if (pasteWith(right))
                continue;

            // The separator is deleted without leaving anything for the
            // parser; emit the left token and put the right-hand token back.
            Token result = state.lagToken;
            state.clearLag();
            state.lookahead.push_back(right);
            return result;
        }

        // The legacy mpp `` paste operator has no meaning outside a macro
        // definition; in a MetaHDL buffer it is an explicit concatenation
        // separator (`for bodies are replayed through this pipeline, so the
        // foreach-only merge in appendSubstituted never sees them).
        if (token.kind == TokenKind::MacroPaste && isMetaHDLColon(token)) {
            Token right = takeToken();
            while (right.kind == TokenKind::MacroPaste && isMetaHDLColon(right))
                right = takeToken();

            if (pasteWith(right))
                continue;

            // Nothing spliceable on the right; drop the operator like `::`.
            Token result = state.lagToken;
            state.clearLag();
            state.lookahead.push_back(right);
            return result;
        }

        auto extent = fileExtentOf(token);
        if (extent.valid && state.lagEnd.valid() && state.lagEnd.buffer() == extent.start.buffer() &&
            state.lagEnd == extent.start && (state.lagPasteable || extent.fromMacro) &&
            isPasteCandidate(token)) {
            SmallVector<Token> results;
            if (Lexer::concatenateTokens(alloc, sourceManager, lexerOptions, state.lagToken, token,
                                         results)) {
                for (size_t i = 0; i + 1 < results.size(); i++)
                    state.outQueue.push_back(results[i]);

                state.lagToken = results.back();
                state.lagEnd = extent.end;
                state.lagPasteable = true;
                continue;
            }
        }

        Token result = state.lagToken;
        state.clearLag();
        state.lookahead.push_back(token);
        return result;
    }
}

//------------------------------------------------------------------------------
// Helpers for directive implementations
//------------------------------------------------------------------------------

void Preprocessor::spliceMetaHDLPastedTokens(SmallVector<Token, 16>& tokens) {
    // Macro actual arguments are collected through peek()/consume() while the
    // preprocessor treats the usage as a macro body, so MetaHDL variables are
    // still unexpanded and the paste lookahead in nextMetaProcessed() never
    // sees them. Expand the variable references here and apply the same
    // implicit concatenation rule to the finished argument list, so `x_`i`
    // becomes one token exactly as it does in ordinary source text.
    if (!isMetaHDLBuffer() || tokens.empty())
        return;

    SmallVector<Token, 16> expanded;
    expanded.reserve(tokens.size());
    for (Token token : tokens) {
        SmallVector<Token, 4> replacement;
        if (token.kind == TokenKind::Directive &&
            token.directiveKind() == SyntaxKind::MacroUsage &&
            metaHDLVariableExpansion(token, replacement)) {
            expanded.append_range(replacement);
            continue;
        }
        expanded.push_back(token);
    }

    if (expanded.size() < 2) {
        tokens = std::move(expanded);
        return;
    }

    auto extentOf = [&](Token token) -> FileExtent {
        FileExtent extent;
        if (sourceManager.isMacroLoc(token.location())) {
            SourceRange range = sourceManager.getExpansionRange(token.location());
            int depth = 0;
            while (range.start().valid() && sourceManager.isMacroLoc(range.start()) &&
                   depth++ < MaxExpansionDepth) {
                range = sourceManager.getExpansionRange(range.start());
            }
            extent.start = range.start();
            extent.end = range.end();
            extent.fromMacro = true;
            extent.valid = true;
            return extent;
        }

        if (sourceManager.isFileLoc(token.location())) {
            extent.start = token.location();
            extent.end = token.location() + token.rawText().size();
            extent.fromMacro = false;
            extent.valid = true;
        }
        return extent;
    };

    SmallVector<Token> result;
    result.reserve(expanded.size());
    for (Token token : expanded) {
        if (!result.empty()) {
            const FileExtent left = extentOf(result.back());
            const FileExtent right = extentOf(token);
            if (left.valid && right.valid && left.end == right.start &&
                (left.fromMacro || right.fromMacro) && isPasteCandidate(result.back()) &&
                isPasteCandidate(token)) {
                SmallVector<Token> pasted;
                if (Lexer::concatenateTokens(alloc, sourceManager, lexerOptions, result.back(),
                                             token, pasted) &&
                    !pasted.empty()) {
                    result.pop_back();
                    result.append_range(pasted);
                    continue;
                }
            }
        }
        result.push_back(token);
    }

    if (result.empty())
        return;
    tokens.clear();
    tokens.append_range(result);
}

bool Preprocessor::isMetaHDLIfDirective(Token token) const {
    return token.kind == TokenKind::Directive &&
           token.directiveKind() == SyntaxKind::MacroUsage && token.valueText() == "`if" &&
           isMetaHDLAtLineStart(token);
}

bool Preprocessor::isMetaHDLDirectiveName(std::string_view name) const {
    return name == "let" || name == "if" || name == "for" || name == "endfor" ||
           name == "foreach" || name == "while" || name == "endwhile" || name == "switch" ||
           name == "case" || name == "default" || name == "breaksw" || name == "endswitch";
}

std::optional<std::string> Preprocessor::lookupMetaHDLValue(std::string_view name) {
    // Legacy mhdlc looks up `define macros before MetaHDL variables.
    auto it = macros.find(name);
    if (it != macros.end() && it->second.syntax) {
        const DefineDirectiveSyntax* directive = it->second.syntax;
        const auto& body = directive->body;
        if (body.size() == 1) {
            Token bodyToken = body[0];
            if (bodyToken.kind == TokenKind::IntegerLiteral)
                return formatMetaHDLNumber(bodyToken.intValue().toDouble());
            if (bodyToken.kind == TokenKind::RealLiteral)
                return formatMetaHDLNumber(bodyToken.realValue());
        }

        std::string text;
        for (Token bodyToken : body) {
            if (!text.empty())
                text.push_back(' ');
            text.append(bodyToken.rawText());
        }
        return text;
    }

    auto& state = metaHDLState();
    auto tokenVariable = state.tokenVariables.find(std::string(name));
    if (tokenVariable != state.tokenVariables.end()) {
        std::string text;
        for (const Token& token : tokenVariable->second) {
            if (!text.empty())
                text.push_back(' ');
            text.append(token.rawText());
        }
        return text;
    }

    auto variable = state.variables.find(std::string(name));
    if (variable != state.variables.end())
        return variable->second.text;

    return std::nullopt;
}

std::optional<double> Preprocessor::evalMetaHDLTokens(std::span<const Token> tokens,
                                                      std::string* err) {
    std::string text;
    for (const Token& token : tokens) {
        if (!text.empty())
            text.push_back(' ');
        text.append(token.rawText());
    }

    ValueLookup lookup = [this](std::string_view name) { return lookupMetaHDLValue(name); };
    return evaluateExpression(text, lookup, err);
}

Token Preprocessor::createMetaHDLNumberToken(std::string_view rawText, double value,
                                             SourceLocation location, const TriviaView& trivia) {
    char* mem = (char*)alloc.allocate(rawText.size(), 1);
    memcpy(mem, rawText.data(), rawText.size());
    std::string_view text(mem, rawText.size());

    if (rawText.find('.') != std::string_view::npos) {
        return Token(alloc, TokenKind::RealLiteral, trivia, text, location, value, false,
                     std::nullopt);
    }

    // Match a lexed literal: slang's number parser takes this value's width as
    // the width of the digits, so a fixed 64-bit value would make `N'd`var
    // look like an overflow of the declared size.
    auto intValue = (uint64_t)(int64_t)value;
    SVInt svInt(64, intValue, false);
    svInt.shrinkToFit();
    return Token(alloc, TokenKind::IntegerLiteral, trivia, text, location, svInt);
}

bool Preprocessor::readMetaHDLLine(SmallVector<Token>& tokens) {
    auto& state = metaHDLState();
    Token next = nextRaw();
    while (next.kind != TokenKind::EndOfFile) {
        if (!next.isOnSameLine()) {
            state.pushBack(next);
            break;
        }
        tokens.push_back(next);
        next = nextRaw();
    }

    if (next.kind == TokenKind::EndOfFile)
        state.pushBack(next);

    return !tokens.empty();
}

void Preprocessor::addMetaHDLTrivia(SmallVectorBase<Trivia>& trivia,
                                    std::span<const Token> tokens) {
    if (!tokens.empty())
        trivia.push_back(Trivia(TriviaKind::SkippedTokens, tokens));
}

//------------------------------------------------------------------------------
// Directive handling
//------------------------------------------------------------------------------

bool Preprocessor::handleMetaHDLDirective(Token token, SmallVectorBase<Trivia>& trivia) {
    if (token.kind != TokenKind::Directive || token.directiveKind() != SyntaxKind::MacroUsage)
        return false;

    auto& state = metaHDLState();

    std::string_view text = token.valueText();
    if (text.empty() || text[0] != '`')
        return false;

    std::string_view name = text.substr(1);

    if (!isMetaHDLDirectiveName(name) || !isMetaHDLAtLineStart(token))
        return expandMetaHDLValue(token, trivia);

    if (name == "let")
        return handleMetaHDLLet(token, trivia);

    if (name == "if")
        return handleMetaHDLIf(token, trivia);

    if (name == "for")
        return handleMetaHDLFor(token, trivia);

    if (name == "foreach")
        return handleMetaHDLForeach(token, trivia);

    if (name == "while")
        return handleMetaHDLWhile(token, trivia);

    if (name == "switch")
        return handleMetaHDLSwitch(token, trivia);

    if (name == "case" || name == "default" || name == "breaksw") {
        SmallVector<Token> line;
        line.push_back(token);
        readMetaHDLLine(line);
        addMetaHDLTrivia(trivia, line.copy(alloc));

        // handleMetaHDLSwitch keeps label / `breaksw tokens that are nested in
        // an open conditional inside the replayed case code, because slicing
        // them out would truncate the conditional. Such a token is ordinary
        // text by the time it is replayed; consume it without a diagnostic.
        // The switch selection has already been decided, so a conditional
        // `breaksw does not stop fallthrough into later cases (see the W1
        // fix round 1 report for the vpp deviation).
        bool inSwitch = false;
        for (auto it = state.frames.rbegin(); it != state.frames.rend(); ++it) {
            if (it->kind == MetaHDLState::Frame::Kind::Switch) {
                inSwitch = true;
                break;
            }
        }

        if (!inSwitch)
            addDiag(diag::MetaHDLUnbalancedDirective, token.range()) << name;
        return true;
    }

    if (name == "endfor" || name == "endwhile") {
        SmallVector<Token> endTokens;
        endTokens.push_back(token);
        addMetaHDLTrivia(trivia, endTokens.copy(alloc));

        if (!state.frames.empty()) {
            auto& frame = state.frames.back();
            bool matches = (frame.kind == MetaHDLState::Frame::Kind::For && name == "endfor") ||
                           (frame.kind == MetaHDLState::Frame::Kind::While &&
                            name == "endwhile");
            if (matches && frame.index >= frame.body.size()) {
                if (!advanceMetaHDLLoop(state.frames.size() - 1))
                    state.frames.pop_back();
                return true;
            }
        }

        addDiag(diag::MetaHDLUnbalancedDirective, token.range()) << name;
        return true;
    }

    if (name == "endswitch") {
        SmallVector<Token> line;
        line.push_back(token);
        readMetaHDLLine(line);
        addMetaHDLTrivia(trivia, line.copy(alloc));
        addDiag(diag::MetaHDLUnbalancedDirective, token.range()) << name;
        return true;
    }

    // Directives implemented by later tasks still need to be consumed so that
    // .mhdl buffers don't report them as unknown directives.
    SmallVector<Token> line;
    line.push_back(token);
    readMetaHDLLine(line);
    addMetaHDLTrivia(trivia, line.copy(alloc));
    return true;
}

Preprocessor::MetaHDLCondTerm
Preprocessor::collectMetaHDLCondBranch(SmallVector<Token>& tokens, Token& terminator,
                                       bool allowElse) {
    auto& state = metaHDLState();
    int depth = 0;

    while (true) {
        Token next = nextRaw();
        if (next.kind == TokenKind::EndOfFile) {
            state.pushBack(next);
            terminator = next;
            return MetaHDLCondTerm::Missing;
        }

        bool isElse = false;
        bool isElsIf = false;
        if (next.kind == TokenKind::Directive) {
            switch (next.directiveKind()) {
                case SyntaxKind::IfDefDirective:
                case SyntaxKind::IfNDefDirective:
                    depth++;
                    break;
                case SyntaxKind::EndIfDirective:
                    if (depth > 0)
                        depth--;
                    else {
                        terminator = next;
                        return MetaHDLCondTerm::EndIf;
                    }
                    break;
                case SyntaxKind::ElseDirective:
                    isElse = depth == 0;
                    break;
                case SyntaxKind::ElsIfDirective:
                    isElsIf = depth == 0;
                    break;
                case SyntaxKind::MacroUsage:
                    if (isMetaHDLIfKeyword(next) && isMetaHDLAtLineStart(next))
                        depth++;
                    break;
                default:
                    break;
            }
        }

        if (isElse || isElsIf) {
            terminator = next;
            if (!allowElse) {
                addDiag(diag::MetaHDLUnbalancedDirective, next.range())
                    << (isElse ? std::string_view("else") : std::string_view("elsif"));
                continue;
            }
            return isElse ? MetaHDLCondTerm::Else : MetaHDLCondTerm::ElsIf;
        }

        tokens.push_back(next);
    }
}

bool Preprocessor::handleMetaHDLIf(Token token, SmallVectorBase<Trivia>& trivia) {
    SmallVector<Token> expression;
    readMetaHDLLine(expression);

    SmallVector<Token> header;
    header.push_back(token);
    header.append_range(expression);
    addMetaHDLTrivia(trivia, header.copy(alloc));

    bool taken = false;
    if (expression.empty()) {
        addDiag(diag::MetaHDLExpectedExpression, token.range()) << std::string_view("if");
    }
    else {
        std::string err;
        auto value = evalMetaHDLTokens(expression, &err);
        if (!value)
            addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        else
            taken = (int)*value != 0;
    }

    auto pushBlock = [this, &token](SmallVector<Token>&& body) {
        pushMetaHDLBlockFrame(std::move(body), token);
    };

    auto addTerminatorTrivia = [this, &trivia](Token terminator) {
        if (!terminator)
            return;
        SmallVector<Token> tokens;
        tokens.push_back(terminator);
        addMetaHDLTrivia(trivia, tokens.copy(alloc));
    };

    SmallVector<Token> branch;
    Token terminator;
    auto term = collectMetaHDLCondBranch(branch, terminator, true);
    if (term == MetaHDLCondTerm::Missing) {
        addDiag(diag::MetaHDLMissingEndDirective, token.range()) << std::string_view("endif");
        return true;
    }

    if (term == MetaHDLCondTerm::ElsIf) {
        addDiag(diag::MetaHDLUnbalancedDirective, terminator.range())
            << std::string_view("elsif");

        SmallVector<Token> ignored;
        Token ignoredTerminator;
        auto ignoredResult = collectMetaHDLCondBranch(ignored, ignoredTerminator, false);
        if (ignoredResult == MetaHDLCondTerm::Missing) {
            addDiag(diag::MetaHDLMissingEndDirective, token.range()) << std::string_view("endif");
        }
        else {
            addTerminatorTrivia(ignoredTerminator);
        }
        return true;
    }

    addTerminatorTrivia(terminator);

    // Collect any else branch before pushing a frame: frames are consumed by
    // nextRaw(), so pushing early would steal tokens from the raw stream.
    SmallVector<Token> selected;
    if (taken)
        selected = std::move(branch);

    if (term == MetaHDLCondTerm::Else) {
        SmallVector<Token> elseBranch;
        Token elseTerminator;
        auto elseResult = collectMetaHDLCondBranch(elseBranch, elseTerminator, false);
        if (elseResult == MetaHDLCondTerm::Missing) {
            addDiag(diag::MetaHDLMissingEndDirective, token.range()) << std::string_view("endif");
            return true;
        }

        addTerminatorTrivia(elseTerminator);
        if (!taken)
            selected = std::move(elseBranch);
    }

    if (!selected.empty())
        pushBlock(std::move(selected));

    return true;
}

void Preprocessor::pushMetaHDLBlockFrame(SmallVector<Token>&& body, Token directive) {
    if (body.empty())
        return;

    auto& state = metaHDLState();
    MetaHDLState::Frame frame;
    frame.kind = MetaHDLState::Frame::Kind::Block;
    frame.body = std::move(body);
    frame.directive = directive;
    frame.lexerDepth = lexerStack.size();
    state.frames.push_back(std::move(frame));
}

void Preprocessor::setMetaHDLVariable(std::string_view name, double value,
                                      SourceLocation definitionLoc) {
    auto& state = metaHDLState();

    MetaHDLState::Variable variable;
    variable.text = formatMetaHDLNumber(value);
    variable.value = std::strtod(variable.text.c_str(), nullptr);
    variable.definitionLoc = definitionLoc;
    state.variables[std::string(name)] = std::move(variable);
    // A numeric assignment replaces a `foreach token value of the same name.
    state.tokenVariables.erase(std::string(name));
}

bool Preprocessor::collectMetaHDLLoopBody(SmallVector<Token>& tokens, std::string_view keyword,
                                          std::string_view endKeyword, Token directive) {
    auto& state = metaHDLState();
    std::string openDirective = "`" + std::string(keyword);
    std::string closeDirective = "`" + std::string(endKeyword);

    int depth = 0;
    while (true) {
        Token next = nextRaw();
        if (next.kind == TokenKind::EndOfFile) {
            state.pushBack(next);
            addDiag(diag::MetaHDLMissingEndDirective, directive.range()) << endKeyword;
            return false;
        }

        if (next.kind == TokenKind::Directive && next.directiveKind() == SyntaxKind::MacroUsage &&
            isMetaHDLAtLineStart(next)) {
            std::string_view text = next.valueText();

            // `for and `foreach share the `endfor terminator, so a collector
            // for either kind has to count both openers; otherwise an inner
            // terminator would be mistaken for the collector's own.
            bool opensBlock = text == openDirective;
            if (endKeyword == "endfor" && (text == "`for" || text == "`foreach"))
                opensBlock = true;

            if (opensBlock) {
                depth++;
            }
            else if (text == closeDirective) {
                if (depth == 0) {
                    // Keep the terminator in the body so that directive line
                    // reads stop at the iteration boundary instead of pulling
                    // tokens from the next iteration.
                    tokens.push_back(next);
                    return true;
                }
                depth--;
            }
        }

        tokens.push_back(next);
    }
}

bool Preprocessor::advanceMetaHDLLoop(size_t frameIndex) {
    auto& state = metaHDLState();
    auto& frame = state.frames[frameIndex];

    std::string err;
    if (frame.kind == MetaHDLState::Frame::Kind::For) {
        auto variable = state.variables.find(frame.variableName);
        double value = variable == state.variables.end() ? 0.0 : variable->second.value;
        SourceLocation definitionLoc = variable == state.variables.end()
                                           ? frame.directive.location()
                                           : variable->second.definitionLoc;

        using StepKind = MetaHDLState::Frame::StepKind;
        switch (frame.stepKind) {
            case StepKind::Increment:
                value += 1.0;
                break;
            case StepKind::Decrement:
                value -= 1.0;
                break;
            case StepKind::AddAssign:
            case StepKind::SubAssign:
            case StepKind::Assign: {
                auto stepValue = evalMetaHDLTokens(frame.stepExpression, &err);
                if (!stepValue) {
                    addDiag(diag::MetaHDLInvalidExpression, frame.directive.range()) << err;
                    return false;
                }
                if (frame.stepKind == StepKind::AddAssign)
                    value += *stepValue;
                else if (frame.stepKind == StepKind::SubAssign)
                    value -= *stepValue;
                else
                    value = *stepValue;
                break;
            }
            case StepKind::None:
                break;
        }

        setMetaHDLVariable(frame.variableName, value, definitionLoc);
    }

    auto condition = evalMetaHDLTokens(frame.condition, &err);
    if (!condition) {
        addDiag(diag::MetaHDLInvalidExpression, frame.directive.range()) << err;
        return false;
    }
    if ((int)*condition == 0)
        return false;

    if (++frame.iterations > (uint64_t)MetaHDLLoopLimit) {
        addDiag(diag::MetaHDLLoopLimit, frame.directive.range()) << (int64_t)MetaHDLLoopLimit;
        return false;
    }

    frame.index = 0;
    return true;
}

bool Preprocessor::handleMetaHDLFor(Token token, SmallVectorBase<Trivia>& trivia) {
    auto& state = metaHDLState();

    SmallVector<Token> line;
    readMetaHDLLine(line);

    SmallVector<Token> headerTrivia;
    headerTrivia.push_back(token);
    headerTrivia.append_range(line);
    addMetaHDLTrivia(trivia, headerTrivia.copy(alloc));

    std::string err;
    SmallVector<Token> inner;
    bool headerOk = extractParenthesized(line, inner, err);
    if (!headerOk)
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;

    SmallVector<Token> init;
    SmallVector<Token> condition;
    SmallVector<Token> step;
    if (headerOk && !splitForHeader(inner, init, condition, step, err)) {
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        headerOk = false;
    }

    std::string variableName;
    SmallVector<Token> initExpression;
    bool initOk = false;
    auto initVariable = init.size() >= 2 ? metaHDLVariableName(init[0]) : std::nullopt;
    if (headerOk && initVariable && init[1].kind == TokenKind::Equals) {
        variableName = std::string(*initVariable);
        initExpression.append_range(std::span<const Token>(init).subspan(2));
        initOk = true;
    }
    else if (headerOk) {
        addDiag(diag::MetaHDLInvalidExpression, token.range())
            << std::string_view("expected 'identifier = expression' as the for initializer");
        headerOk = false;
    }

    // Parse the step before consuming the loop body so all validation happens
    // while the raw stream is still positioned where we expect.
    using StepKind = MetaHDLState::Frame::StepKind;
    StepKind stepKind = StepKind::None;
    SmallVector<Token> stepExpression;
    if (headerOk) {
        auto stepVariable = step.size() >= 2 ? metaHDLVariableName(step[0]) : std::nullopt;
        if (stepVariable) {
            switch (step[1].kind) {
                case TokenKind::DoublePlus:
                    stepKind = StepKind::Increment;
                    break;
                case TokenKind::DoubleMinus:
                    stepKind = StepKind::Decrement;
                    break;
                case TokenKind::PlusEqual:
                    stepKind = StepKind::AddAssign;
                    break;
                case TokenKind::MinusEqual:
                    stepKind = StepKind::SubAssign;
                    break;
                case TokenKind::Equals:
                    stepKind = StepKind::Assign;
                    break;
                default:
                    break;
            }
        }

        if (stepKind == StepKind::None) {
            addDiag(diag::MetaHDLInvalidExpression, token.range())
                << std::string_view("unsupported for loop step");
            headerOk = false;
        }
        else if (stepKind == StepKind::AddAssign || stepKind == StepKind::SubAssign ||
                 stepKind == StepKind::Assign) {
            stepExpression.append_range(std::span<const Token>(step).subspan(2));
        }
    }

    SmallVector<Token> body;
    bool bodyOk = collectMetaHDLLoopBody(body, "for", "endfor", token);
    if (!bodyOk)
        return true;

    if (!headerOk || !initOk)
        return true;

    auto initValue = evalMetaHDLTokens(initExpression, &err);
    if (!initValue) {
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        return true;
    }

    setMetaHDLVariable(variableName, *initValue, init[0].location());

    auto conditionValue = evalMetaHDLTokens(condition, &err);
    if (!conditionValue) {
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        return true;
    }
    if ((int)*conditionValue == 0)
        return true;

    MetaHDLState::Frame frame;
    frame.kind = MetaHDLState::Frame::Kind::For;
    frame.body = std::move(body);
    frame.directive = token;
    frame.endDirective = "`endfor";
    frame.variableName = std::move(variableName);
    frame.condition = std::move(condition);
    frame.stepExpression = std::move(stepExpression);
    frame.stepKind = stepKind;
    frame.iterations = 1;
    frame.lexerDepth = lexerStack.size();
    state.frames.push_back(std::move(frame));
    return true;
}

bool Preprocessor::handleMetaHDLForeach(Token token, SmallVectorBase<Trivia>& trivia) {
    SmallVector<Token> line;
    readMetaHDLLine(line);

    SmallVector<Token> headerTrivia;
    headerTrivia.push_back(token);
    headerTrivia.append_range(line);
    addMetaHDLTrivia(trivia, headerTrivia.copy(alloc));

    std::string err;
    std::string variableName;
    SmallVector<SmallVector<Token>> values;
    bool headerOk = true;

    size_t index = 0;
    auto variable = index < line.size() ? metaHDLVariableName(line[index]) : std::nullopt;
    if (!variable) {
        addDiag(diag::MetaHDLInvalidExpression, token.range())
            << std::string_view("expected a variable name in the foreach header");
        headerOk = false;
    }
    else {
        variableName = std::string(*variable);
        index++;
    }

    if (headerOk && (index >= line.size() || line[index].kind != TokenKind::OpenParenthesis)) {
        addDiag(diag::MetaHDLInvalidExpression, token.range())
            << std::string_view("expected '(' after the foreach variable");
        headerOk = false;
    }

    if (headerOk) {
        SmallVector<Token> inner;
        if (!extractParenthesized(std::span<const Token>(line).subspan(index), inner, err)) {
            addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
            headerOk = false;
        }
        else {
            // Split the value list at top-level commas. Blanks inside value
            // expressions are not separators, so bracket nesting is tracked
            // for all three delimiter pairs.
            Token separator = line[index];
            int depth = 0;
            values.emplace_back();
            for (Token valueToken : inner) {
                if (valueToken.kind == TokenKind::Comma && depth == 0) {
                    if (values.back().empty()) {
                        addDiag(diag::MetaHDLInvalidExpression, valueToken.range())
                            << std::string_view("empty value in the foreach value list");
                        headerOk = false;
                    }
                    separator = valueToken;
                    values.emplace_back();
                    continue;
                }

                switch (valueToken.kind) {
                    case TokenKind::OpenParenthesis:
                    case TokenKind::OpenBracket:
                    case TokenKind::OpenBrace:
                        depth++;
                        break;
                    case TokenKind::CloseParenthesis:
                    case TokenKind::CloseBracket:
                    case TokenKind::CloseBrace:
                        depth--;
                        break;
                    default:
                        break;
                }
                values.back().push_back(valueToken);
            }

            if (values.back().empty()) {
                addDiag(diag::MetaHDLInvalidExpression, separator.range())
                    << std::string_view("empty value in the foreach value list");
                headerOk = false;
            }
        }
    }

    // Consume the body even when the header is malformed so the matching
    // `endfor does not escape to the outer stream.
    SmallVector<Token> body;
    if (!collectMetaHDLLoopBody(body, "foreach", "endfor", token))
        return true;

    // The terminator belongs to the foreach; keep it as trivia instead of
    // replaying it as an unbalanced directive.
    if (!body.empty() && body.back().kind == TokenKind::Directive &&
        body.back().valueText() == "`endfor") {
        SmallVector<Token> endTokens;
        endTokens.push_back(body.back());
        addMetaHDLTrivia(trivia, endTokens.copy(alloc));
        body.pop_back();
    }

    if (!headerOk)
        return true;

    auto appendPasted = [&](SmallVector<Token>& result, Token right) {
        if (result.empty()) {
            result.push_back(right);
            return;
        }

        SmallVector<Token> pasted;
        if (Lexer::concatenateTokens(alloc, sourceManager, lexerOptions, result.back(), right,
                                     pasted) &&
            !pasted.empty()) {
            result.pop_back();
            result.append_range(pasted);
        }
        else {
            result.push_back(right);
        }
    };

    auto appendSubstituted = [&](std::span<const Token> value, SmallVector<Token>& result) {
        bool pasteNext = false;
        for (Token bodyToken : body) {
            bool isVariable = false;
            if (bodyToken.kind == TokenKind::Identifier) {
                isVariable = bodyToken.rawText() == variableName;
            }
            else if (bodyToken.kind == TokenKind::Directive &&
                     bodyToken.directiveKind() == SyntaxKind::MacroUsage) {
                auto name = metaHDLVariableName(bodyToken);
                isVariable = name && *name == variableName;
            }

            if (isVariable) {
                bool first = true;
                for (Token valueToken : value) {
                    SourceLocation expansionLoc = sourceManager.createExpansionLoc(
                        valueToken.location(), bodyToken.range(), variableName);
                    Token replacement =
                        valueToken.clone(alloc,
                                         first ? bodyToken.trivia() : TriviaView(),
                                         valueToken.rawText(), expansionLoc);
                    if (pasteNext) {
                        appendPasted(result, replacement);
                        pasteNext = false;
                    }
                    else {
                        result.push_back(replacement);
                    }
                    first = false;
                }
                continue;
            }

            // Legacy mpp spells explicit concatenation as ``; merge it here so
            // the replayed body never reaches the macro-operator diagnostic.
            if (bodyToken.kind == TokenKind::MacroPaste) {
                if (!result.empty())
                    pasteNext = true;
                continue;
            }

            if (pasteNext) {
                appendPasted(result, bodyToken);
                pasteNext = false;
                continue;
            }

            result.push_back(bodyToken);
        }
    };

    SmallVector<Token> expandedBody;
    for (const auto& value : values)
        appendSubstituted(value, expandedBody);

    // The manual promises that the loop variable keeps its last value after
    // the loop, exactly like `for. A value is a token sequence, so it is kept
    // as tokens and expanded textually after the loop.
    if (!values.empty()) {
        auto& state = metaHDLState();
        state.variables.erase(variableName);
        state.tokenVariables[variableName] = values.back();
    }

    pushMetaHDLBlockFrame(std::move(expandedBody), token);
    return true;
}

bool Preprocessor::handleMetaHDLWhile(Token token, SmallVectorBase<Trivia>& trivia) {
    auto& state = metaHDLState();

    SmallVector<Token> line;
    readMetaHDLLine(line);

    SmallVector<Token> headerTrivia;
    headerTrivia.push_back(token);
    headerTrivia.append_range(line);
    addMetaHDLTrivia(trivia, headerTrivia.copy(alloc));

    std::string err;
    SmallVector<Token> condition;
    bool headerOk = extractParenthesized(line, condition, err);
    if (!headerOk)
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;

    SmallVector<Token> body;
    bool bodyOk = collectMetaHDLLoopBody(body, "while", "endwhile", token);
    if (!bodyOk)
        return true;

    if (!headerOk)
        return true;

    auto conditionValue = evalMetaHDLTokens(condition, &err);
    if (!conditionValue) {
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        return true;
    }
    if ((int)*conditionValue == 0)
        return true;

    MetaHDLState::Frame frame;
    frame.kind = MetaHDLState::Frame::Kind::While;
    frame.body = std::move(body);
    frame.directive = token;
    frame.endDirective = "`endwhile";
    frame.condition = std::move(condition);
    frame.iterations = 1;
    frame.lexerDepth = lexerStack.size();
    state.frames.push_back(std::move(frame));
    return true;
}

bool Preprocessor::handleMetaHDLSwitch(Token token, SmallVectorBase<Trivia>& trivia) {
    SmallVector<Token> line;
    readMetaHDLLine(line);

    SmallVector<Token> headerTrivia;
    headerTrivia.push_back(token);
    headerTrivia.append_range(line);
    addMetaHDLTrivia(trivia, headerTrivia.copy(alloc));

    std::string err;
    SmallVector<Token> expression;
    bool headerOk = extractParenthesized(line, expression, err);
    if (!headerOk)
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;

    SmallVector<Token> body;
    bool bodyOk = collectMetaHDLLoopBody(body, "switch", "endswitch", token);
    if (!bodyOk)
        return true;

    // The collector keeps the matching `endswitch token at the end.
    if (!body.empty() && body.back().kind == TokenKind::Directive &&
        body.back().valueText() == "`endswitch") {
        body.pop_back();
    }

    if (!headerOk)
        return true;

    auto value = evalMetaHDLTokens(expression, &err);
    if (!value) {
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        return true;
    }
    int switchValue = (int)*value;

    struct SwitchItem {
        enum class Kind { Case, Default, Break, Code };

        Kind kind = Kind::Code;
        SmallVector<Token> tokens;
    };

    SmallVector<SwitchItem> items;
    SmallVector<Token> code;
    auto flushCode = [&items, &code]() {
        if (code.empty())
            return;
        SwitchItem item;
        item.kind = SwitchItem::Kind::Code;
        item.tokens = std::move(code);
        items.push_back(std::move(item));
        code.clear();
    };

    int depth = 0;
    // Nesting of open conditional constructs (MetaHDL `if and slang
    // `ifdef/`ifndef) inside the switch body. A `case/`default/`breaksw inside
    // an open conditional is not a switch structure token; slicing it out would
    // truncate the conditional and the replayed `if would then read past
    // `endswitch looking for its `endif.
    int condDepth = 0;
    for (size_t i = 0; i < body.size(); i++) {
        Token current = body[i];
        if (current.kind == TokenKind::Directive) {
            switch (current.directiveKind()) {
                case SyntaxKind::IfDefDirective:
                case SyntaxKind::IfNDefDirective:
                    condDepth++;
                    break;
                case SyntaxKind::EndIfDirective:
                    if (condDepth > 0)
                        condDepth--;
                    break;
                default:
                    break;
            }
        }
        if (current.kind == TokenKind::Directive &&
            current.directiveKind() == SyntaxKind::MacroUsage && isMetaHDLAtLineStart(current)) {
            std::string_view text = current.valueText();
            if (text == "`if") {
                condDepth++;
                code.push_back(current);
                continue;
            }
            if (text == "`switch") {
                depth++;
                code.push_back(current);
                continue;
            }
            if (text == "`endswitch") {
                if (depth > 0)
                    depth--;
                code.push_back(current);
                continue;
            }
            if (depth == 0 && condDepth == 0) {
                if (text == "`case") {
                    flushCode();
                    SwitchItem item;
                    item.kind = SwitchItem::Kind::Case;
                    // Collect the tokens on the same line as the label.
                    size_t j = i + 1;
                    while (j < body.size() && body[j].isOnSameLine()) {
                        item.tokens.push_back(body[j]);
                        j++;
                    }
                    i = j - 1;
                    if (!item.tokens.empty() && item.tokens.back().kind == TokenKind::Colon)
                        item.tokens.pop_back();
                    items.push_back(std::move(item));
                    continue;
                }
                if (text == "`default") {
                    flushCode();
                    SwitchItem item;
                    item.kind = SwitchItem::Kind::Default;
                    items.push_back(std::move(item));
                    // Skip the rest of the label line.
                    while (i + 1 < body.size() && body[i + 1].isOnSameLine())
                        i++;
                    continue;
                }
                if (text == "`breaksw") {
                    flushCode();
                    SwitchItem item;
                    item.kind = SwitchItem::Kind::Break;
                    items.push_back(std::move(item));
                    while (i + 1 < body.size() && body[i + 1].isOnSameLine())
                        i++;
                    continue;
                }
            }
        }
        code.push_back(current);
    }
    flushCode();

    bool active = false;
    bool done = false;
    bool ignoreMore = false;
    SmallVector<Token> selected;

    for (auto& item : items) {
        switch (item.kind) {
            case SwitchItem::Kind::Case: {
                if (!done && !ignoreMore) {
                    // A `case label lists one or more comma-separated values;
                    // every value is evaluated on its own and any match selects
                    // the group.
                    std::string caseErr;
                    bool evaluated = true;
                    bool matched = false;
                    size_t begin = 0;
                    int labelDepth = 0;
                    for (size_t index = 0; index <= item.tokens.size(); ++index) {
                        const bool atEnd = index == item.tokens.size();
                        if (!atEnd) {
                            switch (item.tokens[index].kind) {
                                case TokenKind::OpenParenthesis:
                                case TokenKind::OpenBracket:
                                case TokenKind::OpenBrace:
                                    labelDepth++;
                                    continue;
                                case TokenKind::CloseParenthesis:
                                case TokenKind::CloseBracket:
                                case TokenKind::CloseBrace:
                                    if (labelDepth > 0)
                                        labelDepth--;
                                    continue;
                                case TokenKind::Comma:
                                    if (labelDepth > 0)
                                        continue;
                                    break;
                                default:
                                    continue;
                            }
                        }
                        if (begin == index) {
                            caseErr = "empty value in the switch case label";
                            evaluated = false;
                            break;
                        }
                        auto caseValue =
                            evalMetaHDLTokens(std::span<const Token>(item.tokens)
                                                  .subspan(begin, index - begin),
                                              &caseErr);
                        if (!caseValue) {
                            evaluated = false;
                            break;
                        }
                        if ((int)*caseValue == switchValue) {
                            matched = true;
                            break;
                        }
                        begin = index + 1;
                    }
                    if (!evaluated) {
                        addDiag(diag::MetaHDLInvalidExpression, token.range()) << caseErr;
                        active = false;
                    }
                    else {
                        active = matched;
                    }
                    if (active)
                        done = true;
                }
                break;
            }
            case SwitchItem::Kind::Default:
                if (!done)
                    active = true;
                break;
            case SwitchItem::Kind::Break:
                if (active) {
                    active = false;
                    ignoreMore = true;
                }
                break;
            case SwitchItem::Kind::Code:
                if (active)
                    selected.append_range(item.tokens);
                break;
        }
    }

    if (!selected.empty()) {
        // Tag the frame as a switch so that structural tokens kept inside a
        // nested conditional (handled below) can tell they belong to a switch.
        auto& state = metaHDLState();
        MetaHDLState::Frame frame;
        frame.kind = MetaHDLState::Frame::Kind::Switch;
        frame.body = std::move(selected);
        frame.directive = token;
        frame.lexerDepth = lexerStack.size();
        state.frames.push_back(std::move(frame));
    }
    return true;
}

bool Preprocessor::metaHDLVariableExpansion(Token token, SmallVector<Token, 4>& out) {
    auto& state = metaHDLState();

    std::string_view text = token.valueText();
    if (text.empty() || text[0] != '`')
        return false;

    std::string_view name = text.substr(1);

    // Regular `define macros always win over MetaHDL variables.
    if (findMacro(token).valid())
        return false;

    // A token variable (the last value of a `foreach) expands as its token
    // sequence, so symbolic values such as `byte` survive.
    auto tokenVariable = state.tokenVariables.find(std::string(name));
    if (tokenVariable != state.tokenVariables.end()) {
        const auto& tokens = tokenVariable->second;
        if (tokens.empty())
            return false;
        SourceLocation expansionLoc =
            sourceManager.createExpansionLoc(tokens.front().location(), token.range(), name);
        bool first = true;
        for (const Token& valueToken : tokens) {
            out.push_back(valueToken.clone(alloc, first ? token.trivia() : TriviaView(),
                                           valueToken.rawText(), expansionLoc));
            first = false;
        }
        return true;
    }

    auto variable = state.variables.find(std::string(name));
    if (variable == state.variables.end())
        return false;

    SourceLocation expansionLoc =
        sourceManager.createExpansionLoc(variable->second.definitionLoc, token.range(), name);

    std::string_view valueText = variable->second.text;
    if (!valueText.empty() && valueText.front() == '-') {
        // Emit a separate minus token, matching what the lexer would produce
        // for the negative number text.
        char* mem = (char*)alloc.allocate(1, 1);
        mem[0] = '-';
        out.push_back(Token(alloc, TokenKind::Minus, token.trivia(), std::string_view(mem, 1),
                            expansionLoc));
        out.push_back(createMetaHDLNumberToken(valueText.substr(1),
                                               std::fabs(variable->second.value),
                                               expansionLoc, TriviaView()));
    }
    else {
        out.push_back(createMetaHDLNumberToken(valueText, variable->second.value, expansionLoc,
                                               token.trivia()));
    }
    return true;
}

bool Preprocessor::expandMetaHDLValue(Token token, SmallVectorBase<Trivia>& trivia) {
    SmallVector<Token, 4> replacement;
    if (!metaHDLVariableExpansion(token, replacement))
        return false;
    for (Token& expanded : replacement)
        metaHDLState().pushExpanded(expanded);
    (void)trivia;
    return true;
}

bool Preprocessor::handleMetaHDLLet(Token token, SmallVectorBase<Trivia>& trivia) {
    auto& state = metaHDLState();

    SmallVector<Token> line;
    readMetaHDLLine(line);

    SmallVector<Token> allTokens;
    allTokens.push_back(token);
    allTokens.append_range(line);
    addMetaHDLTrivia(trivia, allTokens.copy(alloc));

    auto variableName = line.size() >= 3 ? metaHDLVariableName(line[0]) : std::nullopt;
    if (line.size() < 3 || !variableName || line[1].kind != TokenKind::Equals) {
        addDiag(diag::MetaHDLExpectedExpression, token.range()) << std::string_view("let");
        return true;
    }

    size_t exprEnd = line.size();
    if (line.back().kind == TokenKind::Semicolon)
        exprEnd--;

    std::string err;
    auto value = evalMetaHDLTokens(std::span<const Token>(line)
                                       .subspan(2, exprEnd - 2),
                                   &err);
    if (!value) {
        addDiag(diag::MetaHDLInvalidExpression, token.range()) << err;
        return true;
    }

    std::string text = formatMetaHDLNumber(*value);

    MetaHDLState::Variable variable;
    variable.text = text;
    variable.value = std::strtod(text.c_str(), nullptr);
    variable.definitionLoc = line[2].location();

    const std::string name(*variableName);
    state.variables[name] = std::move(variable);
    // A numeric assignment replaces a `foreach token value of the same name,
    // exactly like the `for induction-variable assignment above.
    state.tokenVariables.erase(name);
    return true;
}

} // namespace slang::parsing
