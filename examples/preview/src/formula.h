#pragma once

#include <huxerui/richeditor/extension.h>
#include <huxerui/richeditor/format.h>

namespace folio {

/// Persistent type shared by Draftspan's display and inline formulas, including previously saved documents.
inline constexpr std::string_view latex_type = "huxerui.latex";

/// Creates a display formula from delimiter-free LaTeX source with a plain-text fallback.
huxerui::richeditor::CustomBlockData LatexBlock(std::string source);

/// Creates an inline formula from delimiter-free LaTeX source with a single-line fallback.
huxerui::richeditor::InlineObjectData LatexInline(std::string source);

/// Maps Markdown math spans and math fences to Draftspan's persistent formula data.
huxerui::richeditor::MarkdownExtension MarkdownMath();

/// Shared configuration for opening and exporting Draftspan Markdown documents.
const huxerui::richeditor::MarkdownCodec& DocumentMarkdown();

/// Renders display formulas with Lib-Formula, using bitmap fallback for platform text.
std::shared_ptr<const huxerui::richeditor::CustomBlockRenderer> FormulaRenderer();

/// Registers Draftspan's asynchronous Lib-Formula renderer with baseline-aligned text fallback.
huxerui::richeditor::InlineObjectExtension InlineFormulaExtension();

} // namespace folio
