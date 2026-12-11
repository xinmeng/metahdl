//------------------------------------------------------------------------------
// Parser_metahdl.cpp
// MetaHDL (.mhdl) dialect parsing methods
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/diagnostics/ParserDiags.h"
#include "slang/parsing/Parser.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/util/ScopeGuard.h"

namespace slang::parsing {

using namespace syntax;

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
    while (!peek(TokenKind::EndFFKeyword) && !peek(TokenKind::EndOfFile))
        items.push_back(&parseMetaHDLFFItem());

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
    while (!peek(TokenKind::EndFSMKeyword) && !peek(TokenKind::EndOfFile)) {
        if (peek(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon)
            break;

        statements.push_back(&parseStatement());
    }

    SmallVector<MetaHDLFSMStateSyntax*, 4> states;
    while (!peek(TokenKind::EndFSMKeyword) && !peek(TokenKind::EndOfFile)) {
        if (peek(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon) {
            states.push_back(&parseMetaHDLFSMState());
            continue;
        }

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

} // namespace slang::parsing
