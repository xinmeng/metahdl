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

    // Guard against recursive entry into nextMetaProcessed(); directive
    // parsing pulls tokens through peek()/consume(), which must see the raw
    // stream rather than the paste lookahead.
    bool inProcessed = false;

    // Replay frames for directive bodies. Frames are stacked: the innermost
    // frame is drained first, then popped and the outer frame continues.
    struct Frame {
        enum class Kind { Block, For, While, Switch };

        Kind kind = Kind::Block;
        SmallVector<Token> body;
        size_t index = 0;
        Token directive;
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

    auto& path = sourceManager.getFullPath(buffer);
    if (!path.empty() && path.string().ends_with(".mhdl"))
        return true;

    std::string_view name = sourceManager.getFileName(SourceLocation(buffer, 0));
    return name.ends_with(".mhdl");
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

bool Preprocessor::nextMetaHDLToken(Token& token) {
    auto& state = metaHDLState();

    if (auto expandedToken = state.popExpanded()) {
        token = *expandedToken;
        return true;
    }

    if (auto pushed = state.popBack()) {
        token = *pushed;
        return true;
    }

    while (!state.frames.empty()) {
        auto& frame = state.frames.back();
        if (frame.index < frame.body.size()) {
            token = frame.body[frame.index++];
            return true;
        }
        state.frames.pop_back();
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
            auto rightExtent = fileExtentOf(right);
            if (isPasteCandidate(right) && rightExtent.valid) {
                SmallVector<Token> results;
                if (Lexer::concatenateTokens(alloc, sourceManager, lexerOptions, state.lagToken,
                                             right, results)) {
                    for (size_t i = 0; i + 1 < results.size(); i++)
                        state.outQueue.push_back(results[i]);

                    state.lagToken = results.back();
                    state.lagEnd = rightExtent.end;
                    state.lagPasteable = true;
                    continue;
                }
            }

            // Can't paste; emit the left token and let the `:: through.
            Token result = state.lagToken;
            state.clearLag();
            state.lookahead.push_back(token);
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

bool Preprocessor::isMetaHDLIfDirective(Token token) const {
    return token.kind == TokenKind::Directive &&
           token.directiveKind() == SyntaxKind::MacroUsage && token.valueText() == "`if" &&
           isMetaHDLAtLineStart(token);
}

bool Preprocessor::isMetaHDLDirectiveName(std::string_view name) const {
    return name == "let" || name == "if" || name == "for" || name == "endfor" ||
           name == "while" || name == "endwhile" || name == "switch" || name == "case" ||
           name == "default" || name == "breaksw" || name == "endswitch";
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

    auto intValue = (uint64_t)(int64_t)value;
    return Token(alloc, TokenKind::IntegerLiteral, trivia, text, location,
                 SVInt(32, intValue, true));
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
    auto& state = metaHDLState();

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

    auto pushBlock = [&state, &token](SmallVector<Token>&& body) {
        if (body.empty())
            return;
        MetaHDLState::Frame frame;
        frame.kind = MetaHDLState::Frame::Kind::Block;
        frame.body = std::move(body);
        frame.directive = token;
        state.frames.push_back(std::move(frame));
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

bool Preprocessor::expandMetaHDLValue(Token token, SmallVectorBase<Trivia>& trivia) {
    auto& state = metaHDLState();

    std::string_view text = token.valueText();
    if (text.empty() || text[0] != '`')
        return false;

    std::string_view name = text.substr(1);

    // Regular `define macros always win over MetaHDL variables.
    if (findMacro(token).valid())
        return false;

    auto variable = state.variables.find(std::string(name));
    if (variable == state.variables.end())
        return false;

    SourceLocation expansionLoc =
        sourceManager.createExpansionLoc(variable->second.definitionLoc, token.range(), name);
    state.pushExpanded(createMetaHDLNumberToken(variable->second.text, variable->second.value,
                                                expansionLoc, token.trivia()));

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

    if (line.size() < 3 || line[0].kind != TokenKind::Identifier ||
        line[1].kind != TokenKind::Equals) {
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

    state.variables[std::string(line[0].rawText())] = std::move(variable);
    return true;
}

} // namespace slang::parsing
