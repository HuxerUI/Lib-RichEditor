#include "formula.h"

#include <algorithm>
#include <cmath>

#include <huxerui/formula/layout.h>

namespace folio {
namespace {

using namespace huxerui;
using namespace huxerui::richeditor;

std::string NormalizeSource(std::string source) {
  if (source.find('\r') == source.npos) {
    return source;
  }
  std::string normalized;
  normalized.reserve(source.size());
  for (std::size_t i = 0; i < source.size(); ++i) {
    if (source[i] != '\r') {
      normalized += source[i];
    } else if (i + 1 == source.size() || source[i + 1] != '\n') {
      normalized += '\n';
    }
  }
  return normalized;
}

constexpr std::size_t max_formula_bytes = 4096;
constexpr float bitmap_scale = 2.0F;
constexpr double max_bitmap_pixels = 4.0 * 1024.0 * 1024.0;

struct PreparedFormula {
  huxerui::formula::FormulaLayout layout;
  std::optional<VectorAsset> vector;
};

struct RenderedFormula {
  CustomBlockGraphic asset;
  huxerui::formula::FormulaMetrics metrics;
  std::string label;
};

bool FitsFormula(const huxerui::formula::FormulaLayout& layout) {
  const auto size = layout.MeasuredSize();
  return !layout.IsEmpty() && std::isfinite(size.width + size.height) &&
      size.width > 0.0F && size.height > 0.0F && size.width <= 4096.0F && size.height <= 2048.0F;
}

std::optional<PreparedFormula> PrepareFormula(std::string_view source,
                                             const huxerui::formula::FormulaLayoutOptions& options) {
  if (source.empty() || source.size() > max_formula_bytes) {
    return std::nullopt;
  }
  try {
    static huxerui::formula::FormulaCache cache({.max_documents = 64, .max_layouts = 128});
    const auto document = cache.Parse(source, {.strict = true, .max_input_bytes = max_formula_bytes});
    if (!document.IsValid()) {
      return std::nullopt;
    }
    auto layout = cache.Typeset(document, options);
    if (!FitsFormula(layout)) {
      return std::nullopt;
    }
    auto vector = layout.ToVectorAsset();
    if (vector.Succeeded()) {
      return PreparedFormula{std::move(layout), std::move(vector).Value()};
    }
    if (vector.Error() == huxerui::formula::FormulaExportError::RequiresTextRenderer) {
      return PreparedFormula{std::move(layout), std::nullopt};
    }
  } catch (const std::exception&) {
  }
  return std::nullopt;
}

std::optional<RenderedFormula> FinishFormula(PreparedFormula prepared,
                                            const huxerui::formula::FormulaLayoutOptions& options) {
  try {
    if (prepared.vector) {
      return RenderedFormula{std::move(*prepared.vector), prepared.layout.Metrics(), prepared.layout.Document().PlainText()};
    }
    // Platform text needs its actual font metrics and bitmap rendering on the application thread.
    auto measurer = TextMeasurer::Create();
    const auto layout = huxerui::formula::TypesetFormula(prepared.layout.Document(), options, measurer.get());
    const auto size = layout.MeasuredSize();
    if (!FitsFormula(layout) ||
        std::ceil(static_cast<double>(size.width) * bitmap_scale) *
            std::ceil(static_cast<double>(size.height) * bitmap_scale) > max_bitmap_pixels) {
      return std::nullopt;
    }
    auto bitmap = layout.RenderBitmap(bitmap_scale);
    if (bitmap.Succeeded()) {
      return RenderedFormula{std::move(bitmap).Value(), layout.Metrics(), layout.Document().PlainText()};
    }
  } catch (const std::exception&) {
  }
  return std::nullopt;
}

std::optional<CustomBlockGraphic> RenderFormula(const CustomBlockData& block, Color color, float font_size) {
  if (block.type != latex_type || block.version != 1) {
    return std::nullopt;
  }
  const huxerui::formula::FormulaLayoutOptions options{
      .mode = huxerui::formula::FormulaDisplayMode::Display,
      .font_size = font_size + 4.0F,
      .foreground = color,
      .padding = EdgeInsets::All(2.0F),
      .text_font = Font::System(font_size + 4.0F),
  };
  auto prepared = PrepareFormula(block.payload, options);
  if (prepared) {
    if (auto rendered = FinishFormula(std::move(*prepared), options)) {
      return std::move(rendered->asset);
    }
  }
  return std::nullopt;
}

Task<std::optional<InlineObjectGraphic>> RenderInlineFormula(InlineObjectData data, InlineObjectRenderContext context) {
  if (data.type != latex_type || data.version != 1) {
    co_return std::nullopt;
  }
  const huxerui::formula::FormulaLayoutOptions options{
      .font_size = context.font_size,
      .foreground = context.foreground,
      .text_font = Font::System(context.font_size),
      .shaping = {.locale = context.locale},
  };
  auto prepared = co_await RunWorker([](std::string source, huxerui::formula::FormulaLayoutOptions appearance) {
    return PrepareFormula(source, appearance);
  }, std::move(data.payload), options);
  if (prepared) {
    if (auto rendered = FinishFormula(std::move(*prepared), options)) {
      const auto& metrics = rendered->metrics;
      co_return InlineObjectGraphic{std::move(rendered->asset), metrics.size.width, metrics.ascent, metrics.descent,
                                     std::move(rendered->label)};
    }
  }
  co_return std::nullopt;
}

} // namespace

CustomBlockData LatexBlock(std::string source) {
  source = NormalizeSource(std::move(source));
  return {std::string(latex_type), 1, source, source};
}

InlineObjectData LatexInline(std::string source) {
  source = NormalizeSource(std::move(source));
  auto fallback = source;
  std::ranges::replace(fallback, '\n', ' ');
  return {std::string(latex_type), 1, std::move(source), std::move(fallback)};
}

MarkdownExtension MarkdownMath() {
  const auto fence = MarkdownObjectSyntax::FencedBlock("math");
  return {
      .block = MarkdownObjectMapping<CustomBlockData>{
          .type = std::string(latex_type),
          .syntax = {MarkdownObjectSyntax::DoubleDollarBlock(), fence},
          .decode = [](const MarkdownObjectText& input) {
            auto source = std::string_view(input.text);
            if (input.syntax == MarkdownObjectSyntax::DoubleDollarBlock() && source.size() >= 2 &&
                source.starts_with(' ') && source.ends_with(' ')) {
              // Lib-Markdown folds the surrounding display-span line breaks into spaces.
              source.remove_prefix(1);
              source.remove_suffix(1);
            }
            return LatexBlock(std::string(source));
          },
          .encode = [fence](const CustomBlockData& block) -> std::optional<MarkdownObjectText> {
            if (block != LatexBlock(block.payload)) {
              return std::nullopt;
            }
            return MarkdownObjectText{fence, block.payload};
          },
      },
      .inline_object = MarkdownObjectMapping<InlineObjectData>{
          .type = std::string(latex_type),
          .syntax = {MarkdownObjectSyntax::DollarSpan()},
          .decode = [](const MarkdownObjectText& input) { return LatexInline(input.text); },
          .encode = [](const InlineObjectData& object) -> std::optional<MarkdownObjectText> {
            if (object != LatexInline(object.payload)) {
              return std::nullopt;
            }
            return MarkdownObjectText{MarkdownObjectSyntax::DollarSpan(), object.payload};
          },
      },
  };
}

const MarkdownCodec& DocumentMarkdown() {
  static const MarkdownCodec codec({.inline_images = true, .extensions = {MarkdownMath()}});
  return codec;
}

std::shared_ptr<const huxerui::richeditor::CustomBlockRenderer> FormulaRenderer() {
  static const auto renderer = std::make_shared<const CustomBlockRenderer>(RenderFormula);
  return renderer;
}

huxerui::richeditor::InlineObjectExtension InlineFormulaExtension() {
  static const auto renderer = std::make_shared<const InlineObjectRenderer>(RenderInlineFormula);
  return {std::string(latex_type), renderer};
}

} // namespace folio
