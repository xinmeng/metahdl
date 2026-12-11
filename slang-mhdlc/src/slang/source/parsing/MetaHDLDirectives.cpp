//------------------------------------------------------------------------------
// MetaHDLDirectives.cpp
// MetaHDL (.mhdl) preprocessor directive support
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/parsing/MetaHDLDirectives.h"

#include <cmath>
#include <cstdlib>

#include "slang/diagnostics/PreprocessorDiags.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/text/SourceManager.h"
#include "slang/util/BumpAllocator.h"

namespace slang::parsing {

using namespace syntax;

//------------------------------------------------------------------------------
// MetaHDLState: persistent state for the MetaHDL preprocessor dialect. It is
// created lazily the first time a .mhdl buffer is preprocessed.
//------------------------------------------------------------------------------
class Preprocessor::MetaHDLState {
public:
    // Tokens that were read ahead and need to be handed back to the raw stream.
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
};

namespace {

bool isMetaHDLDirectiveName(std::string_view name) {
    return name == "let" || name == "if" || name == "for" || name == "endfor" || name == "while" ||
           name == "endwhile" || name == "switch" || name == "case" || name == "default" ||
           name == "breaksw" || name == "endswitch";
}

} // namespace

Preprocessor::MetaHDLState& Preprocessor::metaHDLState() {
    if (!metaState)
        metaState = std::make_shared<MetaHDLState>();
    return *metaState;
}

Token Preprocessor::nextProcessed() {
    if (!isMetaHDLBuffer())
        return nextProcessedCore();
    return nextMetaProcessed();
}

Token Preprocessor::nextMetaProcessed() {
    return nextProcessedCore();
}

bool Preprocessor::nextMetaHDLToken(Token& token) {
    auto& state = metaHDLState();
    if (auto pushed = state.popBack()) {
        token = *pushed;
        return true;
    }
    return false;
}

bool Preprocessor::isMetaHDLBuffer() const {
    if (lexerStack.empty())
        return false;

    BufferID buffer = lexerStack.back()->getBufferId();
    if (!buffer)
        return false;

    // getFullPath returns the real buffer path, which is what file-based
    // compilations use. Fall back to the (possibly `line-rewritten) display
    // name so in-memory buffers can be named as well.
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

bool Preprocessor::handleMetaHDLDirective(Token token, SmallVectorBase<Trivia>& trivia) {
    if (token.kind != TokenKind::Directive || token.directiveKind() != SyntaxKind::MacroUsage)
        return false;

    std::string_view text = token.valueText();
    if (text.empty() || text[0] != '`')
        return false;

    std::string_view name = text.substr(1);
    if (!isMetaHDLDirectiveName(name) || !isMetaHDLAtLineStart(token))
        return false;

    // Task 9 scaffold: consume the directive and the rest of its line so that
    // .mhdl buffers don't report unknown directives. Individual directive
    // handlers get filled in by later tasks.
    auto& state = metaHDLState();
    SmallVector<Token> skipped;
    skipped.push_back(token);

    Token next = nextRaw();
    while (next.kind != TokenKind::EndOfFile) {
        if (!next.isOnSameLine()) {
            state.pushBack(next);
            break;
        }
        skipped.push_back(next);
        next = nextRaw();
    }

    // nextRaw() pops the source on EOF; hand the terminator back so that the
    // stream can finish normally.
    if (next.kind == TokenKind::EndOfFile)
        state.pushBack(next);

    trivia.push_back(Trivia(TriviaKind::SkippedTokens, skipped.copy(alloc)));
    return true;
}

} // namespace slang::parsing
