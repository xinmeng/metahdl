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

} // namespace slang::parsing
