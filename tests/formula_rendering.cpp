#include <huxerui/huxerui.h>
#include <huxerui/richeditor.h>
#include <huxerui/testing/ui_test.h>

#include <cmath>
#include <map>
#include <optional>
#include <stdexcept>

#include "../examples/preview/src/formula.h"

using namespace huxerui;
using namespace huxerui::richeditor;
using namespace huxerui::testing;

namespace {

constexpr auto inline_math = "x^2 + y^2 = r^2";
constexpr auto inline_text = "\\text{中文} + x";
constexpr auto display_math = "\\sigma = \\sqrt{\\frac{1}{n}\\sum_{i=1}^{n}(x_i-\\mu)^2}";
constexpr auto display_text = "\\text{总和} = \\sum_{i=1}^{n} x_i";
constexpr auto invalid_math = "\\unknowncommand{x}";

struct RenderProbe {
  std::map<std::string, std::optional<CustomBlockGraphic>> blocks;
  std::map<std::string, std::optional<InlineObjectGraphic>> inlines;
  std::optional<State<RichEditorStyle>> appearance;
  std::optional<RichEditorController> editor;
  bool dark = false;
};

std::shared_ptr<RenderProbe> probe;

void Check(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::optional<CustomBlockGraphic> ObserveDisplay(const CustomBlockData& data, Color color, float size) {
  auto graphic = (*folio::FormulaRenderer())(data, color, size);
  probe->blocks.insert_or_assign(data.payload, graphic);
  return graphic;
}

Task<std::optional<InlineObjectGraphic>> ObserveInline(InlineObjectData data, InlineObjectRenderContext context) {
  const auto current = probe;
  const auto source = data.payload;
  const auto renderer = folio::InlineFormulaExtension().render;
  auto graphic = co_await (*renderer)(std::move(data), std::move(context));
  current->inlines.insert_or_assign(source, graphic);
  co_return graphic;
}

View FormulaFixture() {
  static const auto initial = folio::DocumentMarkdown().Import(
      std::string("Before $") + inline_math + "$ and $" + inline_text + "$ after.\n\n"
      "$$\n" + display_math + "\n$$\n\n$$\n" + display_text + "\n$$\n\n$$\n" + invalid_math + "\n$$");
  const auto editor = UseRichEditor(*initial.document);
  const auto theme = probe->dark ? MaterialDarkThemeSpec() : MaterialLightThemeSpec();
  const auto style = UseState(RichEditorStyle{
      .body_font = Font::System(18.0F), .text_color = theme.colors.on_surface,
  });
  probe->appearance = style;
  probe->editor = editor;
  static const auto display = std::make_shared<const CustomBlockRenderer>(ObserveDisplay);
  static const auto inline_renderer = std::make_shared<const InlineObjectRenderer>(ObserveInline);
  return Theme(MaterialThemeDefinition(theme), RichEditor(editor, {
      .style = style.Get(),
      .extensions = {.custom_blocks = {{std::string(folio::latex_type), display}},
                     .inline_objects = {{std::string(folio::latex_type), inline_renderer}}},
  }));
}

void CheckInk(const Bitmap& bitmap, bool dark) {
  Check(bitmap.HasValue() && bitmap.Scale() == 2.0F, "Chinese formulas use a valid high-resolution bitmap");
  const auto pixels = bitmap.Pixels();
  for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) {
    const auto alpha = std::to_integer<unsigned>(pixels[i + 3]);
    const auto red = std::to_integer<unsigned>(pixels[i]);
    if (alpha > 128 && (dark ? red > 160 : red < 128)) {
      return;
    }
  }
  Check(false, "Chinese formula bitmaps contain visible ink matching the active theme");
}

} // namespace

void CheckFormulaRendering() {
  const char* phase = "mount";
  try {
    const Application app(FormulaFixture, {.show_debug_overlay = false});
    for (const auto dark : {false, true}) {
      for (const auto viewport : {Size{760.0F, 740.0F}, Size{360.0F, 640.0F}}) {
        probe = std::make_shared<RenderProbe>();
        probe->dark = dark;
        phase = "mount";
        UiTest ui(app, {.viewport = viewport});
        phase = "resolve inline formulas";
        ui.PumpUntil([] { return probe->inlines.size() == 2; });
        Check(probe->blocks.at(display_math) && std::holds_alternative<VectorAsset>(*probe->blocks.at(display_math)),
              "Display formulas render as vectors");
        Check(probe->blocks.at(display_text) && std::holds_alternative<Bitmap>(*probe->blocks.at(display_text)),
              "Display formulas with Chinese text render through the bitmap fallback");
        CheckInk(std::get<Bitmap>(*probe->blocks.at(display_text)), dark);
        Check(!probe->blocks.at(invalid_math), "Unsupported display formulas retain the source fallback");
        const auto math = probe->inlines.at(inline_math);
        const auto text = probe->inlines.at(inline_text);
        Check(math && std::holds_alternative<VectorAsset>(math->asset), "Inline formulas render as vectors");
        Check(text && std::holds_alternative<Bitmap>(text->asset) && text->accessible_label.find("中文") != std::string::npos,
              "Inline Chinese formulas retain their text and accessibility label");
        CheckInk(std::get<Bitmap>(text->asset), dark);
        Check(text->ascent > 0.0F && text->descent >= 0.0F &&
                  std::abs(text->ascent + text->descent - std::get<Bitmap>(text->asset).IntrinsicSize().height) <= 0.51F,
              "Inline bitmap fallback retains the measured typographic baseline");
        const auto before = probe->editor->Document();
        const auto width = text->width;
        probe->inlines.clear();
        phase = "resize formula text";
        probe->appearance->Update([](RichEditorStyle& style) { style.body_font = Font::System(28.0F); });
        ui.PumpUntil([width] {
          const auto found = probe->inlines.find(inline_text);
          return found != probe->inlines.end() && found->second && found->second->width > width;
        });
        Check(probe->editor->Document() == before, "Changing formula presentation preserves the saved document data");
        auto legacy = folio::LatexBlock("x^2");
        legacy.version = 2;
        Check(!(*folio::FormulaRenderer())(legacy, Color::Black(), 18.0F) &&
                  !(*folio::FormulaRenderer())(folio::LatexBlock(std::string(4097, 'x')), Color::Black(), 18.0F),
              "Unknown formula versions and excessive input retain their source fallback");
      }
    }
    probe.reset();
  } catch (const std::exception& error) {
    const auto detail = std::string(phase) + ", blocks=" + std::to_string(probe ? probe->blocks.size() : 0) +
        ", inline=" + std::to_string(probe ? probe->inlines.size() : 0);
    probe.reset();
    throw std::runtime_error("Formula rendering (" + detail + "): " + error.what());
  }
}
