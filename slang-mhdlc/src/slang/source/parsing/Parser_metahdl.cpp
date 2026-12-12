//------------------------------------------------------------------------------
// Parser_metahdl.cpp
// MetaHDL (.mhdl) dialect parsing methods
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/diagnostics/ParserDiags.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Parser.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/util/ScopeGuard.h"

namespace slang::parsing {

using namespace syntax;
using namespace std::literals;

namespace {

/// Tokens that can start an item in a MetaHDL instance connection list:
/// a named connection (`.`), a prefix / suffix rule (`+`), or a regexp rule
/// (a string literal).
bool isMetaHDLInstanceItemStart(TokenKind kind) {
    switch (kind) {
        case TokenKind::Dot:
        case TokenKind::Plus:
        case TokenKind::Identifier:
        case TokenKind::StringLiteral:
            return true;
        default:
            return false;
    }
}

/// Tokens that terminate a MetaHDL block or an enclosing standard SV construct.
/// Error recovery must stop on these instead of consuming them as if they were
/// block contents.
bool isMetaHDLEndKeyword(TokenKind kind) {
    return SyntaxFacts::isEndKeyword(kind) || kind == TokenKind::EndFFKeyword ||
           kind == TokenKind::EndFSMKeyword || kind == TokenKind::EndRawCodeKeyword;
}

} // namespace

MetaHDLFFItemSyntax& Parser::parseMetaHDLFFItem() {
    auto& target = parseExpression();
    auto comma = expect(TokenKind::Comma);
    auto& expr = parseExpression();

    Token resetComma;
    ExpressionSyntax* resetValue = nullptr;
    if (peek(TokenKind::Comma)) {
        resetComma = consume();
        resetValue = &parseExpression();
    }

    auto semi = expect(TokenKind::Semicolon);
    return factory.metaHDLFFItem(target, comma, expr, resetComma, resetValue, semi);
}

MetaHDLFFStatementSyntax& Parser::parseMetaHDLFFStatement(AttrList attributes) {
    auto keyword = expect(TokenKind::FFKeyword);

    // ff [clk [, rst_n]];
    Token clock;
    Token clockComma;
    Token reset;
    if (peek(TokenKind::Identifier)) {
        clock = consume();
        if (peek(TokenKind::Comma)) {
            clockComma = consume();
            reset = expect(TokenKind::Identifier);
        }
    }

    auto semi = expect(TokenKind::Semicolon);

    SmallVector<MetaHDLFFItemSyntax*, 4> items;
    bool errored = false;
    while (!peek(TokenKind::EndFFKeyword) && !peek(TokenKind::EndOfFile)) {
        // An end keyword here means our `endff` is missing; leave the token for
        // the enclosing construct to handle.
        if (isMetaHDLEndKeyword(peek().kind))
            break;

        uint64_t consumedBefore = getConsumedTokenCount();
        auto* item = &parseMetaHDLFFItem();

        // The item parser can return without consuming anything (e.g. on a
        // stray `)`); drop that empty item, diagnose and skip the offending
        // token so we make progress towards the next item or `endff` instead
        // of looping forever. Compare the token consumption counter rather
        // than source locations: preprocessor loop replays reuse the original
        // body tokens, so consecutive iterations share a location.
        if (getConsumedTokenCount() == consumedBefore) {
            if (!isMetaHDLEndKeyword(peek().kind) && !peek(TokenKind::EndOfFile)) {
                skipToken(errored ? std::nullopt
                                  : std::make_optional(diag::ExpectedStatement));
            }
            errored = true;
        }
        else {
            items.push_back(item);
            errored = false;
        }
    }

    auto endKeyword = expect(TokenKind::EndFFKeyword);
    return factory.metaHDLFFStatement(attributes, keyword, clock, clockComma, reset, semi,
                                      SyntaxList<MetaHDLFFItemSyntax>(alloc, items), endKeyword);
}

MetaHDLFSMStateSyntax& Parser::parseMetaHDLFSMState() {
    auto label = expect(TokenKind::Identifier);
    auto colon = expect(TokenKind::Colon);
    auto& body = parseStatement();
    return factory.metaHDLFSMState(label, colon, body);
}

MetaHDLFSMStatementSyntax& Parser::parseMetaHDLFSMStatement(AttrList attributes) {
    auto keyword = consume();
    SLANG_ASSERT(keyword.kind == TokenKind::FSMKeyword || keyword.kind == TokenKind::FSMNCKeyword);

    // fsm name [, clk [, rst_n]];
    auto name = expect(TokenKind::Identifier);
    Token nameComma;
    Token clock;
    Token clockComma;
    Token reset;
    if (peek(TokenKind::Comma)) {
        nameComma = consume();
        clock = expect(TokenKind::Identifier);
        if (peek(TokenKind::Comma)) {
            clockComma = consume();
            reset = expect(TokenKind::Identifier);
        }
    }

    auto semi = expect(TokenKind::Semicolon);

    // `goto` is only valid while parsing an fsm body.
    metaHDLFSMDepth++;
    auto depthGuard = ScopeGuard([this] { metaHDLFSMDepth--; });

    // Statements that precede the state list form the combinational prologue
    // of the generated state machine (e.g. default assignments).
    SmallVector<StatementSyntax*, 4> statements;
    bool errored = false;
    while (!peek(TokenKind::EndFSMKeyword) && !peek(TokenKind::EndOfFile)) {
        // A state label starts the state list.
        if (peek(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon)
            break;

        // An end keyword here means our `endfsm` is missing; leave the token
        // for the enclosing construct to handle.
        if (isMetaHDLEndKeyword(peek().kind))
            break;

        if (!isPossibleStatement(peek().kind)) {
            // parseStatement would report and return without consuming, so
            // skip the offending token here to make progress.
            skipToken(errored ? std::nullopt : std::make_optional(diag::ExpectedStatement));
            errored = true;
            continue;
        }

        uint64_t consumedBefore = getConsumedTokenCount();
        auto* statement = &parseStatement();

        // parseStatement reports and returns without consuming anything when it
        // cannot parse a statement. Drop that empty statement and skip the
        // offending token so we can recover at the state list or `endfsm`.
        // Compare the token consumption counter rather than source locations:
        // preprocessor loop replays reuse the original body tokens, so
        // consecutive iterations share a location.
        if (getConsumedTokenCount() == consumedBefore) {
            if (!isMetaHDLEndKeyword(peek().kind) && !peek(TokenKind::EndOfFile)) {
                skipToken(errored ? std::nullopt
                                  : std::make_optional(diag::ExpectedStatement));
            }
            errored = true;
        }
        else {
            statements.push_back(statement);
            errored = false;
        }
    }

    SmallVector<MetaHDLFSMStateSyntax*, 4> states;
    while (!peek(TokenKind::EndFSMKeyword) && !peek(TokenKind::EndOfFile)) {
        if (peek(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon) {
            states.push_back(&parseMetaHDLFSMState());
            continue;
        }

        // An end keyword here means our `endfsm` is missing; leave the token
        // for the enclosing construct to handle.
        if (isMetaHDLEndKeyword(peek().kind))
            break;

        // Anything else after the state list is unexpected; report and skip.
        addDiag(diag::ExpectedStatement, peek().range());
        skipToken(std::nullopt);
    }

    auto endKeyword = expect(TokenKind::EndFSMKeyword);

    SyntaxKind kind = keyword.kind == TokenKind::FSMNCKeyword
                          ? SyntaxKind::MetaHDLFSMNCStatement
                          : SyntaxKind::MetaHDLFSMStatement;

    return factory.metaHDLFSMStatement(
        kind, attributes, keyword, name, nameComma, clock, clockComma, reset, semi,
        SyntaxList<StatementSyntax>(alloc, statements),
        SyntaxList<MetaHDLFSMStateSyntax>(alloc, states), endKeyword);
}

MetaHDLGotoStatementSyntax& Parser::parseMetaHDLGotoStatement(NamedLabelSyntax* label,
                                                              AttrList attributes) {
    auto keyword = expect(TokenKind::GotoKeyword);
    if (metaHDLFSMDepth == 0)
        addDiag(diag::MetaHDLGotoOutsideFSM, keyword.location());

    auto target = expect(TokenKind::Identifier);
    auto semi = expect(TokenKind::Semicolon);
    return factory.metaHDLGotoStatement(label, attributes, keyword, target, semi);
}

MemberSyntax& Parser::parseMetaHDLControlStatement(AttrList attributes) {
    auto keyword = expect(TokenKind::MetaHDLKeyword);

    // `metahdl message "text";`, `metahdl parse "verbatim";` and
    // `metahdl exit;` use identifiers that are not dialect keywords.
    if (peek(TokenKind::Identifier)) {
        std::string_view text = peek().valueText();
        if (text == "message"sv && peek(1).kind == TokenKind::StringLiteral) {
            auto message = consume();
            auto value = consume();
            auto semi = expect(TokenKind::Semicolon);
            return factory.metaHDLMessageStatement(attributes, keyword, message, value, semi);
        }

        if (text == "parse"sv && peek(1).kind == TokenKind::StringLiteral) {
            auto parseKeyword = consume();
            auto command = consume();
            auto semi = expect(TokenKind::Semicolon);
            addDiag(diag::MetaHDLParseNotSupported, command.range());
            return factory.metaHDLParseStatement(attributes, keyword, parseKeyword, command, semi);
        }

        if (text == "exit"sv && peek(1).kind == TokenKind::Semicolon) {
            auto exitKeyword = consume();
            auto semi = consume();
            return factory.metaHDLExitStatement(attributes, keyword, exitKeyword, semi);
        }
    }

    // metahdl var; | metahdl + var; | metahdl - var; | metahdl var = value;
    Token op;
    if (peek(TokenKind::Plus) || peek(TokenKind::Minus))
        op = consume();

    auto name = expect(TokenKind::Identifier);

    Token equals;
    ExpressionSyntax* value = nullptr;
    if (peek(TokenKind::Equals)) {
        equals = consume();
        value = &parseExpression();
    }

    auto semi = expect(TokenKind::Semicolon);
    return factory.metaHDLControlStatement(attributes, keyword, op, name, equals, value, semi);
}

MetaHDLRawCodeSyntax& Parser::parseMetaHDLRawCode(AttrList attributes) {
    auto keyword = expect(TokenKind::RawCodeKeyword);

    // The lexer hands us the verbatim block contents as a single raw token.
    SmallVector<Token, 4> content;
    while (!peek(TokenKind::EndRawCodeKeyword) && !peek(TokenKind::EndOfFile))
        content.push_back(consume());

    auto endKeyword = expect(TokenKind::EndRawCodeKeyword);
    return factory.metaHDLRawCode(attributes, keyword, TokenList(alloc, content), endKeyword);
}

MetaHDLNonPortDeclarationSyntax& Parser::parseMetaHDLNonPortDeclaration(AttrList attributes) {
    auto keyword = expect(TokenKind::NonPortKeyword);
    // Optional packed dimensions: `nonport [2:0] name;`. The dimensions are
    // preserved so inference gives the internal signal its declared width.
    auto dimensions = parseDimensionList();
    auto name = expect(TokenKind::Identifier);
    auto semi = expect(TokenKind::Semicolon);
    return factory.metaHDLNonPortDeclaration(attributes, keyword, dimensions, name, semi);
}

MetaHDLForcePortDeclarationSyntax& Parser::parseMetaHDLForcePortDeclaration(
    AttrList attributes) {
    auto forceKeyword = expect(TokenKind::ForceKeyword);
    // Reuse the standard port declaration parser for the direction, type,
    // declarators and initializer that follow `force`.
    auto& declaration = parsePortDeclaration({});
    return factory.metaHDLForcePortDeclaration(attributes, forceKeyword, declaration);
}

bool Parser::isMetaHDLInstantiation() {
    uint32_t index = 0;
    if (peek(index++).kind != TokenKind::Identifier)
        return false;

    // Skip over an optional parameter value assignment.
    bool hasParameters = false;
    if (peek(index).kind == TokenKind::Hash) {
        if (peek(++index).kind != TokenKind::OpenParenthesis)
            return false;

        hasParameters = true;
        index++;
        if (!scanTypePart<isNotInType>(index, TokenKind::OpenParenthesis,
                                       TokenKind::CloseParenthesis)) {
            return false;
        }
    }

    bool hasInstanceName = false;
    if (peek(index).kind == TokenKind::Identifier) {
        hasInstanceName = true;
        index++;
    }

    // An explicit connection list always means an instantiation.
    if (peek(index).kind == TokenKind::OpenParenthesis)
        return !isDriveStrength(peek(index + 1).kind);

    // A bare `module_name;` is an instantiation with no instance name and
    // implicit connections. `type name;` is left to the declaration parser,
    // but a parameterized form (`module #(params) inst;`) is always an
    // instantiation in the MetaHDL dialect.
    if (peek(index).kind == TokenKind::Semicolon)
        return !hasInstanceName || hasParameters;

    return false;
}

MetaHDLInstanceItemSyntax& Parser::parseMetaHDLInstanceItem() {
    if (peek(TokenKind::Dot)) {
        auto dot = consume();
        auto portName = expect(TokenKind::Identifier);
        auto openParen = expect(TokenKind::OpenParenthesis);
        ExpressionSyntax* expr = nullptr;
        if (!peek(TokenKind::CloseParenthesis))
            expr = &parseExpression();

        auto closeParen = expect(TokenKind::CloseParenthesis);
        return factory.metaHDLInstanceConnection(dot, portName, openParen, expr, closeParen);
    }

    if (peek(TokenKind::Plus)) {
        // Suffix rule: + _22
        auto plus = consume();
        auto suffix = expect(TokenKind::Identifier);
        return factory.metaHDLConnectionRule(Token(), plus, suffix, Token());
    }

    if (peek(TokenKind::Identifier)) {
        // Dotless implicit named connection: `port(expr)`. It is the same
        // connection as `.port(expr)`; the dot is synthesized so the CST and
        // downstream resolution can share one node shape.
        if (peek(1).kind == TokenKind::OpenParenthesis) {
            auto portName = consume();
            auto openParen = expect(TokenKind::OpenParenthesis);
            ExpressionSyntax* expr = nullptr;
            if (!peek(TokenKind::CloseParenthesis))
                expr = &parseExpression();

            auto closeParen = expect(TokenKind::CloseParenthesis);
            auto dot = missingToken(TokenKind::Dot, portName.location());
            return factory.metaHDLInstanceConnection(dot, portName, openParen, expr,
                                                     closeParen);
        }

        // Bare connection item: `port;` is the statement form of the implicit
        // same-name connection `.port(port)`. The dot and the parentheses are
        // synthesized, and the connected expression is an identifier naming
        // the port itself, so inference and lowering see the same node shape
        // as an explicitly written `.port(port)`.
        if (peek(1).kind == TokenKind::Semicolon) {
            auto portName = consume();
            auto dot = missingToken(TokenKind::Dot, portName.location());
            auto openParen = missingToken(TokenKind::OpenParenthesis, portName.location());
            auto closeParen = missingToken(TokenKind::CloseParenthesis,
                                          portName.location() + portName.rawText().size());
            auto& expr = factory.identifierName(portName);
            return factory.metaHDLInstanceConnection(dot, portName, openParen, &expr,
                                                     closeParen);
        }

        // Prefix rule: x_ +
        auto prefix = consume();
        auto plus = expect(TokenKind::Plus);
        return factory.metaHDLConnectionRule(prefix, plus, Token(), Token());
    }

    if (peek(TokenKind::StringLiteral)) {
        // Regexp rule: "s/o/out/g"
        auto regex = consume();
        return factory.metaHDLConnectionRule(Token(), Token(), Token(), regex);
    }

    addDiag(diag::ExpectedPortConnection, peek().range());
    skipToken(std::nullopt);
    return factory.metaHDLConnectionRule(Token(), Token(), Token(), Token());
}

MetaHDLInstanceSyntax& Parser::parseMetaHDLInstance(AttrList attributes) {
    auto moduleName = expect(TokenKind::Identifier);
    auto parameters = parseParameterValueAssignment();

    Token instanceName;
    if (peek(TokenKind::Identifier))
        instanceName = consume();

    Token openParen;
    Token closeParen;
    SeparatedSyntaxList<MetaHDLInstanceItemSyntax> items;
    if (peek(TokenKind::OpenParenthesis)) {
        openParen = consume();

        SmallVector<TokenOrSyntax, 16> buffer;
        auto current = peek();
        if (isEndOfParenList(current.kind))
            closeParen = expect(TokenKind::CloseParenthesis);
        else if (!isMetaHDLInstanceItemStart(current.kind)) {
            // Same shape as the generic list parser: report at the open
            // parenthesis and leave a missing close token.
            if (!haveDiagAtCurrentLoc())
                addDiag(diag::ExpectedPortConnection, openParen.location());
            closeParen = missingToken(TokenKind::CloseParenthesis, current.location());
        }
        else {
            while (true) {
                // A token that cannot start an item (for example a port
                // declaration keyword in sources that mix declarations into
                // the list) ends the list here; the closing `)` expectation
                // below reports it and the enclosing member parser takes
                // over, so the following text is not swallowed as items.
                if (!isMetaHDLInstanceItemStart(peek().kind))
                    break;

                buffer.push_back(&parseMetaHDLInstanceItem());

                auto next = peek();
                if (next.kind == TokenKind::CloseParenthesis ||
                    next.kind == TokenKind::EndOfFile) {
                    break;
                }

                // `,` separates the legacy connection rules; `;` separates
                // the statement style items that newer sources mix into the
                // same list (bare `port;` connections and port declarations).
                if (next.kind == TokenKind::Comma || next.kind == TokenKind::Semicolon) {
                    buffer.push_back(consume());
                    auto after = peek();
                    if (after.kind == TokenKind::CloseParenthesis ||
                        after.kind == TokenKind::EndOfFile) {
                        break;
                    }
                    continue;
                }

                // Missing separator: report it and skip to the next separator
                // or the end of the list so parsing can make progress.
                addDiag(diag::ExpectedToken, next.location())
                    << LexerFacts::getTokenKindText(TokenKind::Comma);
                while (!peek(TokenKind::Comma) && !peek(TokenKind::Semicolon) &&
                       !peek(TokenKind::CloseParenthesis) &&
                       !peek(TokenKind::EndOfFile)) {
                    skipToken(std::nullopt);
                }

                auto recovered = peek();
                if (recovered.kind == TokenKind::CloseParenthesis ||
                    recovered.kind == TokenKind::EndOfFile) {
                    break;
                }
                buffer.push_back(consume());
            }
            closeParen = expect(TokenKind::CloseParenthesis);
        }

        items = SeparatedSyntaxList<MetaHDLInstanceItemSyntax>(alloc, buffer);
    }

    auto semi = expect(TokenKind::Semicolon);
    return factory.metaHDLInstance(attributes, moduleName, parameters, instanceName, openParen,
                                   items, closeParen, semi);
}

} // namespace slang::parsing
