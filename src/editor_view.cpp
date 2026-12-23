#include <huxerui/richeditor.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include <huxerui/app.h>
#include <huxerui/transfer.h>
#include <huxerui/gesture.h>
#include <huxerui/lifecycle.h>
#include <huxerui/paint.h>
#include <huxerui/resource.h>
#include <huxerui/scroll.h>
#include <huxerui/theme.h>

#include "code_highlighting.h"
#include "decoration_analysis.h"
#include "editor_clipboard.h"
#include "editor_layout.h"
#include "editor_session.h"
#include "editor_view_internal.h"
#include "inline_presentation.h"

namespace huxerui::richeditor {
namespace detail {
namespace {

constexpr std::uint64_t inline_semantic_id = std::uint64_t{1} << 63;

const EditorKeymap& BuiltinKeymap() {
  static const auto bindings = [] {
    EditorKeymap result;
    for (const auto& shortcut : DefaultEditorShortcuts()) {
      for (const auto keys : shortcut.defaults) {
        result.push_back({keys, shortcut.command});
      }
    }
    return result;
  }();
  return bindings;
}

bool IsConfigurableKey(Key key) {
  if (key == Key::A || key == Key::C || key == Key::V || key == Key::X) {
    return false;
  }
  return (key >= Key::A && key <= Key::Z) || (key >= Key::Digit0 && key <= Key::Digit9) ||
      (key >= Key::Backquote && key <= Key::Slash) || (key >= Key::F1 && key <= Key::F12);
}

enum class WordUnit { Space, Word, Single };

WordUnit Classify(std::string_view grapheme) {
  if (grapheme.empty()) {
    return WordUnit::Single;
  }
  const auto first = static_cast<unsigned char>(grapheme.front());
  if (first < 128) {
    if (first == ' ' || first == '\t' || first == '\n') {
      return WordUnit::Space;
    }
    return ((first >= '0' && first <= '9') || (first >= 'a' && first <= 'z') ||
            (first >= 'A' && first <= 'Z') || first == '_') ? WordUnit::Word : WordUnit::Single;
  }
  // Use one caret cluster for Han, kana, emoji and other scripts without space-delimited words.
  return first >= 0xE0 ? WordUnit::Single : WordUnit::Word;
}

Point ResizeCorner(Rect bounds) { return {bounds.x + bounds.width, bounds.y + bounds.height}; }

bool LinkActivationModifier(KeyModifiers modifiers) {
  return (modifiers.control || modifiers.meta) && !modifiers.shift && !modifiers.alt;
}

class EditorClient final : public TextInputClient, public TextSelectionClient,
                           public std::enable_shared_from_this<EditorClient> {
public:
  EditorClient(ViewNode& node, std::shared_ptr<EditorSession> editor, const std::shared_ptr<EditorViewport>& viewport,
               std::shared_ptr<const EditorKeymap> keymap,
               std::function<void(const ClipboardWriteFailure&)> clipboard_write_failed)
      : editor_(std::move(editor)), scroll_(viewport->scroll), keymap_(std::move(keymap)),
        generation_(editor_->Generation()), node_(&node), viewport_(viewport),
        clipboard_write_failed_(std::move(clipboard_write_failed)) {}

  void SetKeymap(std::shared_ptr<const EditorKeymap> keymap) { keymap_ = std::move(keymap); }
  void SetClipboardAttachments(std::shared_ptr<const ClipboardAttachmentProvider> provider) {
    if (clipboard_attachments_ != provider) {
      clipboard_attachments_ = std::move(provider);
      InvalidateClipboardRequest();
    }
  }
  void InvalidateClipboardRequest() { ++clipboard_request_; }
  EditorSession& Editor() const { return *editor_; }
  bool Current() const { return generation_ == editor_->Generation(); }
  bool HasGeometry() const { return Current() && layout_.IsCurrent(editor_->VisibleDocument()); }
  EditorLayout& Layout() { return layout_; }
  void GeometryChanged() { ++geometry_revision_; }
  void SetViewportOrigin(Point origin) {
    if (origin != viewport_origin_) {
      viewport_origin_ = origin;
      GeometryChanged();
    }
  }
  void Detach() {
    node_ = nullptr;
    layout_ = {};
  }
  void SetBlockControlActive(bool active) {
    if (active) {
      block_control_ = BlockControl{editor_->SelectionOffsets(), editor_->ContentRevision()};
    } else {
      block_control_.reset();
    }
  }

  bool CanRevealCaret(TextSelection selection) {
    if (block_control_ &&
        (selection != block_control_->selection || editor_->ContentRevision() != block_control_->content_revision)) {
      block_control_.reset();
    }
    return !block_control_;
  }

  TextInputConfiguration Configuration() const override {
    return {.multiline = true,
            .read_only = editor_->IsReadOnly(),
            .keyboard_policy = wait_for_body_press_ || block_control_ || editor_->SelectedAtomicBlock()
                ? SoftwareKeyboardPolicy::Manual : SoftwareKeyboardPolicy::Automatic};
  }

  void WaitForBodyPress() { wait_for_body_press_ = true; }
  void OnBodyPress() {
    if (!editor_->IsReadOnly()) {
      wait_for_body_press_ = false;
    }
  }
  bool WaitingForBodyPress() const { return wait_for_body_press_; }

  TextInputState State() const override {
    return {session_, editor_->Revision() + geometry_revision_, editor_->ContentRevision(), editor_->SelectionOffsets(),
            editor_->CompositionRange()};
  }

  TextInputState BeginTextInput(TextInputSessionId id) override {
    session_ = id;
    return State();
  }

  void EndTextInput(TextInputSessionId id, TextInputEndReason) override {
    if (id == session_) {
      InvalidateClipboardRequest();
      if (Current()) {
        editor_->FinishComposition();
      }
      session_ = 0;
    }
  }

  TextInputApplyResult ApplyTextInput(const TextInputCommandBatch& batch) override {
    if (!Matches(batch.session_id)) {
      return {TextInputResultCode::SessionMismatch};
    }
    preferred_x_.reset();
    return {editor_->Apply(batch.commands) ? TextInputResultCode::Ok : TextInputResultCode::Rejected};
  }

  TextInputContext QueryTextInputContext(TextInputSessionId id, TextOffset start, TextOffset length) const override {
    if (!Matches(id)) {
      return {TextInputResultCode::SessionMismatch, id};
    }
    if (start < 0 || length < 0) {
      return {TextInputResultCode::Rejected, id};
    }
    const auto& document = editor_->VisibleDocument();
    const auto total = DocumentAccess::Get(document).index.Length();
#if defined(__EMSCRIPTEN__)
    // The Web input element synchronizes its complete value using absolute offsets.
    if (start == 0 && length == 0) {
      length = total;
    }
#endif
    start = std::min(start, total);
    auto end = start + std::min(length, total - start);
    try {
      (void)PositionAt(document, start);
    } catch (const std::invalid_argument&) {
      --start;
    }
    try {
      (void)PositionAt(document, end);
    } catch (const std::invalid_argument&) {
      ++end;
    }
    return {TextInputResultCode::Ok, id, start, total, TextSlice(document, {start, end}),
            editor_->SelectionOffsets(), editor_->CompositionRange()};
  }

  TextInputGeometry QueryTextInputGeometry(TextInputSessionId id, TextRange range) const override {
    if (!Matches(id)) {
      return {TextInputResultCode::SessionMismatch, id, {}, {}};
    }
    if (!HasGeometry() || !range.IsValid()) {
      return {TextInputResultCode::Rejected, id, {}, {}};
    }
    try {
      const auto& document = editor_->VisibleDocument();
      (void)PositionAt(document, range.start);
      (void)PositionAt(document, range.end);
      const auto selection = editor_->SelectionOffsets();
      const auto affinity = selection.active == range.end ? selection.affinity : TextAffinity::Downstream;
      auto fragments = layout_.Ranges(document, range);
      for (auto& rect : fragments) {
        rect = ToNode(rect);
      }
      return {TextInputResultCode::Ok, id, ToNode(layout_.Caret(document, {range.end, affinity})),
              std::move(fragments)};
    } catch (const std::invalid_argument&) {
      return {TextInputResultCode::Rejected, id, {}, {}};
    }
  }

  TextInputPositionResult QueryTextInputPosition(TextInputSessionId id, Point point) const override {
    if (!Matches(id)) {
      return {TextInputResultCode::SessionMismatch, id};
    }
    if (!HasGeometry() || !std::isfinite(point.x) || !std::isfinite(point.y)) {
      return {TextInputResultCode::Rejected, id};
    }
    return {TextInputResultCode::Ok, id, Hit(point)};
  }

  TextPosition Hit(Point point) const {
    return layout_.Hit(editor_->VisibleDocument(), ContentPoint(point));
  }

  Point ContentPoint(Point point) const { return point - ContentOrigin(); }
  Rect ToNode(Rect rect) const { return AtOrigin(rect, ContentOrigin()); }

  std::optional<EditorLayout::LinkLocation> LinkAt(Point point) const {
    return layout_.LinkAt(editor_->VisibleDocument(), ContentPoint(point));
  }

  std::optional<BlockId> TaskAt(Point point) const {
    return HasGeometry() ? layout_.TaskAt(ContentPoint(point)) : std::nullopt;
  }

  bool HitsAtomicBlock(Point point) const {
    const auto index = LeafIndex(editor_->VisibleDocument(), Hit(point).offset);
    const auto* bounds = layout_.Rows()[index].AtomicBounds();
    return bounds && bounds->Contains(ContentPoint(point));
  }

  void Select(Point point, bool extend) {
    preferred_x_.reset();
    const auto caret = Hit(point);
    const auto& document = editor_->VisibleDocument();
    const auto index = LeafIndex(document, caret.offset);
    const auto& row = layout_.Rows()[index];
    if (const auto* bounds = row.AtomicBounds(); !extend && bounds && bounds->Contains(ContentPoint(point))) {
      const auto start = DocumentAccess::Get(document).index.At(index).start;
      editor_->Select({start, start + 1});
      return;
    }
    SetCaret(caret, extend);
  }

  std::optional<TextOffset> InlineAt(Point point) const {
    const auto& document = editor_->VisibleDocument();
    const auto ordinal = LeafIndex(document, Hit(point).offset);
    const auto& row = layout_.Rows()[ordinal];
    const auto content = ContentPoint(point);
    if (row.cell && !layout_.VisibleCell(row).Contains(content)) {
      return std::nullopt;
    }
    const auto origin = layout_.Origin(row);
    const auto found = std::ranges::find_if(row.inline_objects, [&](const EditorLayout::InlineBox& box) {
      return AtOrigin(box.bounds, origin).Contains(content);
    });
    if (found == row.inline_objects.end()) {
      return std::nullopt;
    }
    return DocumentAccess::Get(document).index.At(ordinal).start + found->offset;
  }

  TextEditingActionStatus GetTextEditingActionStatus(TextEditingAction action, const Clipboard&) const override {
    if (!Current()) {
      return TextEditingActionStatus::Disabled;
    }
    if (action == TextEditingAction::SelectAll) {
      return editor_->CommandStatus(SelectAll{}).enabled ? TextEditingActionStatus::Handle
                                                         : TextEditingActionStatus::Disabled;
    }
    const auto range = editor_->SelectionOffsets().Range();
    if ((action != TextEditingAction::Paste && range.IsCollapsed()) ||
        (action != TextEditingAction::Copy && editor_->IsReadOnly()) ||
        (action == TextEditingAction::Cut && editor_->CompositionRange()) ||
        (action != TextEditingAction::Copy && !CanEditTextRange(editor_->VisibleDocument(), range))) {
      return TextEditingActionStatus::Disabled;
    }
    return TextEditingActionStatus::Handle;
  }

  void PerformTextEditingAction(TextEditingAction action, const Clipboard&) override;
  bool PasteFromClipboard(bool plain_only);

  bool ClearSelection() override {
    // Dismiss the window's touch overlay while keeping the logical range available to an external toolbar.
    return false;
  }

  bool SelectWord(Point point) override {
    if (!HasGeometry() || layout_.TaskAt(ContentPoint(point))) {
      return false;
    }
    const auto hit = Hit(point);
    const auto& document = editor_->VisibleDocument();
    const auto leaf = DocumentAccess::Get(document).index.AtOffset(hit.offset);
    const auto* atomic = layout_.Rows()[leaf.ordinal].AtomicBounds();
    if (atomic && atomic->Contains(ContentPoint(point))) {
      editor_->Select({leaf.start, leaf.start + 1, hit.affinity});
      return true;
    }
    const auto object = InlineAt(point);
    const auto range = object ? TextRange{*object, *object + 1} : WordAt(hit.offset);
    editor_->Select({range.start, range.end, hit.affinity});
    return true;
  }

  bool ExtendSelection(Point point, bool start_handle) override {
    if (!HasGeometry()) {
      return false;
    }
    const auto range = editor_->SelectionOffsets().Range();
    if (range.IsCollapsed()) {
      return false;
    }
    const auto metrics = scroll_.Metrics();
    const auto y = point.y - viewport_origin_.y;
    if (y < 8.0F || y > metrics.viewport_extent - 8.0F) {
      scroll_.ScrollBy(y < 8.0F ? -14.0F : 14.0F);
    }
    const auto caret = Hit(point);
    editor_->Select(start_handle ? TextSelection{range.end, std::min(caret.offset, range.end), caret.affinity}
                                 : TextSelection{range.start, std::max(caret.offset, range.start), caret.affinity});
    return true;
  }

  std::optional<TextSelectionGeometry> QuerySelectionGeometry() const override {
    if (!Current()) {
      return std::nullopt;
    }
    if (!HasGeometry()) {
      return TextSelectionGeometry{};
    }
    const auto& document = editor_->VisibleDocument();
    const auto selection = editor_->SelectionOffsets();
    const auto range = selection.Range();
    if (editor_->IsReadOnly() && range.IsCollapsed()) {
      return std::nullopt;
    }
    const auto metrics = scroll_.Metrics();
    const auto visible = [&](Rect rect) -> std::optional<Rect> {
      if (rect.y + rect.height >= metrics.offset && rect.y <= metrics.offset + metrics.viewport_extent) {
        return ToNode(rect);
      }
      return std::nullopt;
    };
    if (const auto selected = editor_->SelectedAtomicBlock()) {
      const auto* bounds = layout_.Rows()[*selected].AtomicBounds();
      return TextSelectionGeometry{.toolbar_anchor = bounds ? visible(*bounds) : std::nullopt};
    }
    const auto caret = [&](TextPosition position) -> std::optional<Rect> {
      const auto rect = layout_.Caret(document, position);
      const auto& row = layout_.Rows()[LeafIndex(document, position.offset)];
      if (row.cell && !rect.Intersects(layout_.VisibleCell(row))) {
        return std::nullopt;
      }
      return visible(rect);
    };
    const auto start = caret({range.start, selection.active == range.start
        ? selection.affinity : TextAffinity::Downstream});
    const auto end = caret({range.end, selection.active == range.end
        ? selection.affinity : TextAffinity::Upstream});
    auto anchor = start ? start : end;
    if (!anchor) {
      for (const auto& rect : layout_.Ranges(document, range)) {
        if ((anchor = visible(rect))) {
          break;
        }
      }
    }
    return TextSelectionGeometry{start, end, anchor};
  }

  Color SelectionHandleColor() const noexcept override { return layout_.AccentColor(); }

  TextInputKeyResult HandleTextKey(const KeyEvent& event) override;

private:
  struct ClipboardEdit {
    std::uint64_t request;
    std::uint64_t revision;
    TextRange range;
    TextEditingAction action;
  };

  ClipboardEdit BeginClipboardEdit(TextEditingAction action) {
    return {++clipboard_request_, editor_->Revision(), editor_->SelectionOffsets().Range(), action};
  }
  bool Active() const { return node_ && node_->IsEnabled() && node_->IsFocused() && Current(); }
  bool ClipboardRequestCurrent(const ClipboardEdit& edit) const {
    return node_ && clipboard_request_ == edit.request;
  }
  bool ClipboardEditCurrent(const ClipboardEdit& edit) const {
    return Active() && ClipboardRequestCurrent(edit) && editor_->Revision() == edit.revision;
  }
  bool ClipboardWriteCurrent(const ClipboardEdit& edit) const {
    return edit.action == TextEditingAction::Cut ? ClipboardEditCurrent(edit) && !editor_->IsReadOnly()
                                                 : ClipboardRequestCurrent(edit);
  }
  void ReplaceClipboardSelection(TextRange range, std::string text, bool plain_only = false);
  void StartClipboardWrite(TextEditingAction action);
  static Task<void> WriteWithAttachments(std::shared_ptr<EditorClient> self, std::shared_ptr<Clipboard> clipboard,
                                         ClipboardEdit edit, std::vector<std::string> references,
                                         std::size_t byte_budget, TransferItem item, Bytes payload);
  static Task<void> FinishClipboardWrite(std::shared_ptr<EditorClient> self, std::shared_ptr<Clipboard> clipboard,
                                         ClipboardEdit edit, TransferItem fallback, Task<bool> operation);
  static Task<void> FinishClipboardPaste(std::shared_ptr<EditorClient> self, ClipboardEdit edit, bool plain_only,
                                         Task<IoResult<TransferItem>> operation);

  // Language changes and popup focus restoration leave this editing position intact.
  struct BlockControl {
    TextSelection selection;
    std::uint64_t content_revision;
  };

  bool Matches(TextInputSessionId id) const { return Current() && id != 0 && id == session_; }
  Point ContentOrigin() const { return {viewport_origin_.x, viewport_origin_.y - scroll_.Offset()}; }

  void SetCaret(TextPosition position, bool extend) {
    const auto old = editor_->SelectionOffsets();
    if (editor_->Select({extend ? old.anchor : position.offset, position.offset, position.affinity}) &&
        HasGeometry() && extend && position.offset < old.anchor) {
      const auto caret = layout_.Caret(editor_->VisibleDocument(), position);
      const auto metrics = scroll_.Metrics();
      if (caret.y < metrics.offset + 6.0F) {
        scroll_.ScrollTo(caret.y - 6.0F);
      }
    }
  }

  TextOffset Adjacent(TextOffset offset, bool forward) const;
  TextRange WordAt(TextOffset offset) const;
  TextPosition Vertical(TextPosition position, bool down, bool page);
  TextInputKeyResult EditKey(const KeyEvent& event, TextSelection selection, bool word);

  std::shared_ptr<EditorSession> editor_;
  ScrollController scroll_;
  std::shared_ptr<const EditorKeymap> keymap_;
  std::uint64_t generation_;
  std::uint64_t geometry_revision_ = 0;
  TextInputSessionId session_ = 0;
  ViewNode* node_;
  std::weak_ptr<EditorViewport> viewport_;
  std::shared_ptr<const ClipboardAttachmentProvider> clipboard_attachments_;
  std::function<void(const ClipboardWriteFailure&)> clipboard_write_failed_;
  std::uint64_t clipboard_request_ = 0;
  std::optional<float> preferred_x_;
  bool wait_for_body_press_ = false;
  Point viewport_origin_{};
  std::optional<BlockControl> block_control_;
  EditorLayout layout_;
};

void EditorClient::PerformTextEditingAction(TextEditingAction action, const Clipboard& clipboard) {
  if (!Active() || GetTextEditingActionStatus(action, clipboard) != TextEditingActionStatus::Handle) {
    return;
  }
  switch (action) {
    case TextEditingAction::SelectAll:
      InvalidateClipboardRequest();
      editor_->Execute(SelectAll{});
      break;
    case TextEditingAction::Cut:
    case TextEditingAction::Copy:
      StartClipboardWrite(action);
      break;
    case TextEditingAction::Paste:
      PasteFromClipboard(false);
      break;
  }
}

void EditorClient::ReplaceClipboardSelection(TextRange range, std::string text, bool plain_only) {
  preferred_x_.reset();
  editor_->PasteText(range, text, plain_only);
}

void EditorClient::StartClipboardWrite(TextEditingAction action) {
  using Reason = ClipboardWriteFailureReason;
  const auto viewport = viewport_.lock();
  if (!viewport || !viewport->clipboard) {
    return;
  }
  const auto& clipboard = viewport->clipboard;
  const auto& tasks = viewport->clipboard_tasks;
  const auto edit = BeginClipboardEdit(action);
  const auto fragment = editor_->SelectedFragment();
  auto plain = PlainTextSlice(editor_->VisibleDocument(), edit.range);
  const bool plain_cut = action == TextEditingAction::Cut && fragment && IsPlainClipboardSelection(*fragment);
  const bool can_write_fragment = SupportsClipboardFragmentWrite();
  const bool oversized_text = plain.size() > clipboard_text_limit;
  TransferItem item;
  if (!oversized_text) {
    item = plain_cut && !can_write_fragment ? TransferItem{.text = std::move(plain)}
                                           : ClipboardRepresentations(std::move(plain), fragment);
  }
  auto failure = oversized_text ? Reason::TooLarge : Reason::UnsupportedFormat;
  if (fragment && can_write_fragment) {
    failure = Reason::TooLarge;
    if (auto payload = EncodeClipboardFragment(*fragment)) {
      auto references = ClipboardAttachmentReferences(fragment->content);
      if (references.empty()) {
        auto publication = item;
        publication.custom_formats.emplace(fragment_clipboard_type, std::move(*payload));
        auto operation = clipboard->WriteItemAsync(std::move(publication));
        if (action == TextEditingAction::Cut) {
          item.html.reset();
          if (!plain_cut) {
            item.text.reset();
          }
        }
        tasks.Launch(FinishClipboardWrite(shared_from_this(), clipboard, edit, std::move(item), std::move(operation)));
        return;
      }
#if !defined(__EMSCRIPTEN__)
      if (const auto budget = ClipboardAttachmentBudget(payload->size(), references)) {
        failure = Reason::AttachmentUnavailable;
        if (clipboard_attachments_ && clipboard_attachments_->read) {
          tasks.Launch(WriteWithAttachments(shared_from_this(), clipboard, edit, std::move(references),
                                            *budget, std::move(item), std::move(*payload)));
          return;
        }
      }
#else
      failure = Reason::UnsupportedFormat;
#endif
    }
  }
  if (!item.text || (action == TextEditingAction::Cut && !plain_cut)) {
    clipboard_write_failed_({action, failure});
    return;
  }
  if (plain_cut) {
    item.html.reset();
  }
  TransferItem fallback{.text = item.html ? item.text : std::nullopt};
  auto operation = clipboard->WriteItemAsync(std::move(item));
  tasks.Launch(FinishClipboardWrite(shared_from_this(), clipboard, edit, std::move(fallback), std::move(operation)));
}

Task<void> EditorClient::WriteWithAttachments(std::shared_ptr<EditorClient> self, std::shared_ptr<Clipboard> clipboard,
                                             ClipboardEdit edit, std::vector<std::string> references,
                                             std::size_t byte_budget,
                                             TransferItem item, Bytes payload) {
  using Reason = ClipboardWriteFailureReason;
  const bool cut = edit.action == TextEditingAction::Cut;
  if (!self->ClipboardWriteCurrent(edit)) {
    co_return;
  }
  const auto provider = self->clipboard_attachments_;
  auto attachments = co_await provider->read(references, byte_budget);
  if (!self->ClipboardWriteCurrent(edit)) {
    co_return;
  }
  std::optional<Reason> failure;
  if (!attachments.Succeeded()) {
    failure = attachments.Error().code == IoErrorCode::TooLarge ? Reason::TooLarge : Reason::AttachmentUnavailable;
  } else if (!HasAllClipboardAttachments(references, attachments.Value())) {
    failure = Reason::AttachmentUnavailable;
  } else if (!AppendClipboardAttachments(payload, attachments.Value())) {
    failure = Reason::TooLarge;
  }

  if (failure) {
    if (cut || !item.text) {
      self->clipboard_write_failed_({edit.action, *failure});
      co_return;
    }
    TransferItem fallback{.text = item.html ? item.text : std::nullopt};
    auto operation = clipboard->WriteItemAsync(std::move(item));
    co_await FinishClipboardWrite(self, clipboard, edit, std::move(fallback), std::move(operation));
    co_return;
  }

  auto publication = item;
  publication.custom_formats.emplace(fragment_clipboard_type, std::move(payload));
  auto operation = clipboard->WriteItemAsync(std::move(publication));
  co_await FinishClipboardWrite(self, clipboard, edit, cut ? TransferItem{} : std::move(item), std::move(operation));
}

Task<void> EditorClient::FinishClipboardWrite(std::shared_ptr<EditorClient> self, std::shared_ptr<Clipboard> clipboard,
                                             ClipboardEdit edit, TransferItem fallback, Task<bool> operation) {
  const bool cut = edit.action == TextEditingAction::Cut;
  bool published = co_await std::move(operation);
  if (!published && fallback.html && self->ClipboardWriteCurrent(edit)) {
    TransferItem plain{.text = fallback.text};
    published = co_await clipboard->WriteItemAsync(std::move(fallback));
    fallback = std::move(plain);
  }
  if (!published && fallback.text && self->ClipboardWriteCurrent(edit)) {
    published = co_await clipboard->WriteItemAsync(std::move(fallback));
  }
  if (!self->ClipboardWriteCurrent(edit)) {
    co_return;
  }
  if (!published) {
    self->clipboard_write_failed_({edit.action, ClipboardWriteFailureReason::PublicationRejected});
  } else if (cut) {
    self->ReplaceClipboardSelection(edit.range, {});
  }
}

bool EditorClient::PasteFromClipboard(bool plain_only) {
  const auto viewport = viewport_.lock();
  if (!Active() || !viewport || !viewport->clipboard ||
      GetTextEditingActionStatus(TextEditingAction::Paste, *viewport->clipboard) != TextEditingActionStatus::Handle) {
    return false;
  }
  const auto edit = BeginClipboardEdit(TextEditingAction::Paste);
  TransferFormats options{.text = true, .html = !plain_only};
  if (!plain_only) {
    options.custom_mime_types.emplace_back(fragment_clipboard_type);
  }
  auto operation = viewport->clipboard->ReadItemAsync(std::move(options));
  viewport->clipboard_tasks.Launch(FinishClipboardPaste(shared_from_this(), edit, plain_only, std::move(operation)));
  return true;
}

Task<void> EditorClient::FinishClipboardPaste(std::shared_ptr<EditorClient> self, ClipboardEdit edit, bool plain_only,
                                             Task<IoResult<TransferItem>> operation) {
  auto clipboard = co_await std::move(operation);
  if (!clipboard.Succeeded() || !self->ClipboardEditCurrent(edit) || self->editor_->IsReadOnly()) {
    co_return;
  }
  auto& editor = *self->editor_;
  auto& item = clipboard.Value();
  if (!plain_only && !editor.CompositionRange()) {
    const auto custom = item.custom_formats.find(fragment_clipboard_type);
    if (custom != item.custom_formats.end()) {
      if (auto decoded = DecodeClipboardFragment(custom->second);
          decoded && CanInsertFragment(editor.VisibleDocument(), edit.range, decoded->fragment)) {
        if (decoded->attachments.empty()) {
          if (editor.Execute(InsertFragment{std::move(decoded->fragment)})) {
            co_return;
          }
        } else if (const auto provider = self->clipboard_attachments_; provider && provider->stage) {
          auto staged = co_await provider->stage(std::move(decoded->attachments));
          if (!self->ClipboardEditCurrent(edit) || editor.IsReadOnly()) {
            co_return;
          }
          if (staged.Succeeded()) {
            auto fragment = RebaseClipboardFragment(std::move(decoded->fragment), staged->DestinationReferences());
            if (fragment && editor.Execute(InsertFragment{std::move(*fragment)})) {
              staged->Commit();
              co_return;
            }
          }
        }
      }
    }
  }
  if (!plain_only && item.html) {
    auto styled = item.ToAttributedText();
    if (styled.Succeeded() && styled->Length() != 0) {
      const bool has_formatting = !styled->StyleRanges().empty() || !styled->LinkRanges().empty();
      if (!editor.CompositionRange() && has_formatting) {
        try {
          if (editor.Execute(InsertFragment{FragmentFromAttributedText(styled.Value())})) {
            co_return;
          }
        } catch (const std::invalid_argument&) {
          // The plain representation can still be used if the attributed value cannot form a document.
        }
      }
      if (!has_formatting || !item.text || item.text->empty()) {
        self->ReplaceClipboardSelection(edit.range, styled->PlainText());
        co_return;
      }
    }
  }
  if (item.text && !item.text->empty()) {
    self->ReplaceClipboardSelection(edit.range, std::move(*item.text), plain_only);
  }
}

TextOffset EditorClient::Adjacent(TextOffset offset, bool forward) const {
  const auto& document = editor_->VisibleDocument();
  const auto index = LeafIndex(document, offset);
  const auto& storage = DocumentAccess::Get(document);
  const auto& leaf = storage.index.At(index);
  const auto local = offset - leaf.start;
  const auto& row = layout_.Rows()[index];
  if (forward) {
    return local == DocumentAccess::Body(leaf.block).Length()
        ? std::min(storage.index.Length(), offset + 1) : leaf.start + row.AdjacentCaretOffset(local, true);
  }
  return local == 0 ? std::max<TextOffset>(0, offset - 1) : leaf.start + row.AdjacentCaretOffset(local, false);
}

TextRange EditorClient::WordAt(TextOffset offset) const {
  const auto& document = editor_->VisibleDocument();
  const auto index = LeafIndex(document, offset);
  const auto& leaf = DocumentAccess::Get(document).index.At(index);
  const auto& body = DocumentAccess::Body(leaf.block);
  const auto& row = layout_.Rows()[index];
  if (body.Length() == 0) {
    return {offset, offset};
  }
  const auto local = offset - leaf.start;
  auto start = local == body.Length() ? row.AdjacentCaretOffset(local, false) : local;
  auto end = row.AdjacentCaretOffset(start, true);
  const auto kind = Classify(body.TextInRange({start, end}));
  if (kind != WordUnit::Single) {
    while (start > 0) {
      const auto previous = row.AdjacentCaretOffset(start, false);
      if (Classify(body.TextInRange({previous, start})) != kind) {
        break;
      }
      start = previous;
    }
    while (end < body.Length()) {
      const auto next = row.AdjacentCaretOffset(end, true);
      if (Classify(body.TextInRange({end, next})) != kind) {
        break;
      }
      end = next;
    }
  }
  return {leaf.start + start, leaf.start + end};
}

TextPosition EditorClient::Vertical(TextPosition position, bool down, bool page) {
  const auto& document = editor_->VisibleDocument();
  const auto& leaves = DocumentAccess::Get(document).index;
  const auto& rows = layout_.Rows();
  auto index = LeafIndex(document, position.offset);
  auto line = rows[index].LineIndex({position.offset - leaves.At(index).start, position.affinity});
  preferred_x_ = preferred_x_.value_or(layout_.Caret(document, position).x);
  if (page) {
    const auto caret = layout_.Caret(document, position);
    return layout_.Hit(document,
                        {*preferred_x_, caret.y + caret.height / 2 + (down ? 1 : -1) * scroll_.ViewportExtent()});
  }
  if (down && line + 1 < rows[index].layout.Lines().size()) {
    ++line;
  } else if (!down && line != 0) {
    --line;
  } else {
    const auto next = layout_.AdjacentRow(index, down, *preferred_x_);
    if (next == index) {
      return rows[index].image ? TextPosition{leaves.At(index).start + down} : position;
    }
    index = next;
    if (rows[index].image) {
      return {leaves.At(index).start + !down};
    }
    line = down ? 0 : rows[index].layout.Lines().size() - 1;
  }
  const auto bounds = rows[index].layout.Lines()[line].bounds;
  return layout_.Hit(document, index, {*preferred_x_, rows[index].origin.y + bounds.y + bounds.height / 2});
}

TextInputKeyResult EditorClient::EditKey(const KeyEvent& event, TextSelection selection, bool word) {
  constexpr auto handled = TextInputKeyResult::Handled;
  constexpr auto unhandled = TextInputKeyResult::Unhandled;
  if (editor_->IsReadOnly()) {
    return unhandled;
  }
  TextInputCommand command{.kind = TextInputCommandKind::CommitText};
  if (event.key == Key::Escape && editor_->CompositionRange()) {
    command.kind = TextInputCommandKind::CancelComposition;
  } else if (event.key == Key::Enter && !event.modifiers.control && !event.modifiers.meta && !event.modifiers.alt) {
    editor_->BreakLine(event.modifiers.shift);
    return handled;
  } else if (event.key == Key::Backspace || event.key == Key::Delete) {
    if (editor_->CompositionRange()) {
      return unhandled;
    }
    if (selection.IsCollapsed()) {
      if (event.key == Key::Backspace && !word && !event.modifiers.meta && editor_->BackspaceAtStart()) {
        return handled;
      }
      if (!HasGeometry()) {
        return unhandled;
      }
      const bool forward = event.key == Key::Delete;
      auto other = Adjacent(selection.active, forward);
      if (word) {
        const auto range = WordAt(forward ? selection.active : other);
        other = forward ? std::max(other, range.end) : std::min(other, range.start);
      }
      command.target = TextRange{std::min(selection.active, other), std::max(selection.active, other)};
    }
  } else if (!event.text.empty() && !event.modifiers.control && !event.modifiers.meta) {
    command.text = event.text;
  } else {
    return unhandled;
  }
  editor_->Apply(std::span(&command, 1));
  return handled;
}

TextInputKeyResult EditorClient::HandleTextKey(const KeyEvent& event) {
  constexpr auto handled = TextInputKeyResult::Handled;
  constexpr auto unhandled = TextInputKeyResult::Unhandled;
  if (!Current() || event.type != KeyEventType::Down) {
    return unhandled;
  }
  const auto mods = event.modifiers;
  if ((mods.control || mods.meta) && !mods.alt) {
    if (event.key == Key::Enter && !mods.shift) {
      if (editor_->SelectedInlineObject()) {
        return unhandled;
      }
      if (!event.repeat && editor_->Execute(ContinueInParagraph{})) {
        return handled;
      }
    } else if (IsConfigurableKey(event.key)) {
      const auto& bindings = keymap_ ? *keymap_ : BuiltinKeymap();
      const auto match = std::ranges::find(bindings, KeyCombination{event.key, mods}, &EditorKeyBinding::keys);
      if (match != bindings.end()) {
        const auto& command = match->command;
        if (!event.repeat || std::holds_alternative<Undo>(command) || std::holds_alternative<Redo>(command)) {
          editor_->Execute(command);
        }
        return handled;
      }
    }
  }

  const auto selection = editor_->SelectionOffsets();
  const auto range = selection.Range();
  TextPosition caret{selection.active, selection.affinity};
  const bool word = mods.control || mods.alt;
  if (!HasGeometry()) {
    return EditKey(event, selection, word);
  }
  const auto& document = editor_->VisibleDocument();
  const auto index = LeafIndex(document, caret.offset);
  const auto& leaf = DocumentAccess::Get(document).index.At(index);
  const auto& row = layout_.Rows()[index];
  switch (event.key) {
  case Key::Tab: {
    if (mods.control || mods.meta || mods.alt || editor_->CompositionRange()) {
      return unhandled;
    }
    if (!row.cell) {
      const bool changed = mods.shift ? editor_->Execute(OutdentList{}) : editor_->Execute(IndentList{});
      if (changed) {
        preferred_x_.reset();
      }
      return changed ? handled : unhandled;
    }
    const auto& table = layout_.Tables()[row.cell->table];
    if (mods.shift && index == table.first) {
      return unhandled;
    }
    if (!mods.shift && index + 1 == table.first + table.rows * table.columns) {
      if (!event.repeat && range.IsCollapsed() && editor_->AppendTableRow()) {
        preferred_x_.reset();
        return handled;
      }
      return event.repeat ? handled : unhandled;
    }
    const auto next = mods.shift ? index - 1 : index + 1;
    preferred_x_.reset();
    SetCaret({DocumentAccess::Get(document).index.At(next).start}, false);
    return handled;
  }
  case Key::ArrowLeft:
  case Key::ArrowRight: {
    preferred_x_.reset();
    const bool forward = event.key == Key::ArrowRight;
    if (!mods.shift && !range.IsCollapsed()) {
      caret.offset = forward ? range.end : range.start;
    } else if (mods.meta) {
      const auto line = row.LineRange(row.LineIndex({caret.offset - leaf.start, caret.affinity}));
      caret.offset = leaf.start + (forward ? line.end : line.start);
    } else {
      auto next = Adjacent(caret.offset, forward);
      if (word) {
        const auto boundary = WordAt(forward ? caret.offset : next);
        next = forward ? std::max(next, boundary.end) : std::min(next, boundary.start);
      }
      caret.offset = next;
    }
    caret.affinity = forward ? TextAffinity::Downstream : TextAffinity::Upstream;
    break;
  }
  case Key::Home:
  case Key::End: {
    preferred_x_.reset();
    const bool end = event.key == Key::End;
    const auto line = row.LineRange(row.LineIndex({caret.offset - leaf.start, caret.affinity}));
    caret = mods.meta || mods.control
        ? TextPosition{end ? DocumentAccess::Get(document).index.Length() : 0}
        : TextPosition{leaf.start + (end ? line.end : line.start),
                       end ? TextAffinity::Upstream : TextAffinity::Downstream};
    break;
  }
  case Key::ArrowUp:
  case Key::ArrowDown:
    if (mods.meta) {
      caret = {event.key == Key::ArrowDown ? DocumentAccess::Get(document).index.Length() : 0};
    } else {
      caret = Vertical(caret, event.key == Key::ArrowDown, false);
    }
    break;
  case Key::PageUp:
  case Key::PageDown:
    caret = Vertical(caret, event.key == Key::PageDown, true);
    break;
  default:
    preferred_x_.reset();
    return EditKey(event, selection, word);
  }
  SetCaret(caret, mods.shift);
  return handled;
}

struct Surface;
class EditorExtension final : public NodeExtension {
public:
  EditorExtension(ViewNode& node, const Surface& surface) : node_(node) { Update(node, surface); }
  ~EditorExtension() override { client_->Detach(); }

  void Update(ViewNode&, const Surface& surface);
  std::shared_ptr<TextInputClient> GetTextInputClient() noexcept override { return client_; }
  TextSelectionClient* GetTextSelectionClient() noexcept override { return client_.get(); }

  PaintInvalidation PrepareGeometry(ViewNode& node, TextMeasurer& measurer) override {
    const auto bounds = node.ContentBounds();
    const auto width = bounds.width;
    if (!client_->Current()) {
      ResetClient();
    }
    const float content_width = width > 0.0F ? std::max(1.0F, width - viewport_->style.content_padding.Horizontal())
                                             : 0.0F;
    if (content_width != viewport_->content_width.Get() || !node.IsEnabled()) {
      resize_.reset();
    }
    viewport_->content_width = content_width;
    if (width <= 0) {
      viewport_->geometry = EditorViewport::Geometry{};
      return PaintInvalidation::None;
    }
    client_->SetViewportOrigin({bounds.x, bounds.y});
    const auto revision = editor_->Revision();
    const bool edited = revision != observed_revision_;
    const bool read_only = editor_->IsReadOnly();
    const bool mode_changed = read_only != std::exchange(observed_read_only_, read_only);
    if (mode_changed) {
      client_->InvalidateClipboardRequest();
      if (read_only) {
        resize_.reset();
        client_->WaitForBodyPress();
      }
      InvalidateSemantics();
    }
    if (edited) {
      if (resize_ && resize_->revision != revision) {
        resize_.reset();
      }
      observed_revision_ = revision;
      blink_start_.reset();
      caret_visible_ = true;
      InvalidateSemantics();
      if (node.IsFocused() && editor_->SelectedAtomicBlock()) {
        HideKeyboard();
      }
    }
    auto& layout = client_->Layout();
    const bool appearance_changed = layout.Theme() != viewport_->theme || layout.Style() != viewport_->style;
    const auto inline_revision = viewport_->inline_revision.Get();
    const auto image_revision = viewport_->image_revision.Get();
    const auto previous_scroll = viewport_->scroll.Metrics().offset;
    std::optional<std::pair<std::size_t, float>> anchor;
    if (!edited && !follow_caret_ && !aligned_reveal_ && layout.IsCurrent(editor_->VisibleDocument()) &&
        (observed_inline_revision_ != inline_revision || observed_image_revision_ != image_revision)) {
      const auto& rows = layout.Rows();
      const auto row = std::ranges::lower_bound(rows, previous_scroll, {}, &EditorLayout::Row::Bottom);
      if (row != rows.end()) {
        anchor = {static_cast<std::size_t>(row - rows.begin()), row->Top()};
      }
    }
    observed_inline_revision_ = inline_revision;
    observed_image_revision_ = image_revision;
    const bool laid_out = layout.Prepare(
        measurer, editor_->VisibleDocument(), width, viewport_->theme, viewport_->style, viewport_->locale,
        viewport_->images, image_revision, resize_ && resize_->preview.width != resize_->original.width
            ? std::optional(resize_->preview) : std::nullopt, viewport_->extensions, viewport_->inline_graphics,
        inline_revision, viewport_->document_directory);
    if (laid_out) {
      viewport_->height = layout.Height();
      if (anchor && viewport_->scroll.ScrollTo(previous_scroll + layout.Rows()[anchor->first].Top() - anchor->second)) {
        observed_scroll_.offset = viewport_->scroll.Metrics().offset;
      }
      touch_table_.reset();
      InvalidateSemantics();
    }
    const auto selection = editor_->SelectionOffsets();
    const bool decorations_changed = UpdateDecorations();
    const TextPosition caret{selection.active, selection.affinity};
    const bool follow_focused_caret = client_->CanRevealCaret(selection) && node.IsFocused();
    if (mode_changed) {
      focused_ = follow_focused_caret;
      follow_caret_ = false;
    }
    const bool follow_caret = follow_focused_caret &&
        (read_only || !client_->WaitingForBodyPress() || edited);
    const bool revealed = !mode_changed && !task_press_ && (edited || laid_out) && follow_caret &&
        layout.RevealCaret(editor_->VisibleDocument(), caret);
    const bool scrolled = UpdateScroll(follow_caret, caret, edited && !mode_changed, laid_out);
    PublishViewportGeometry(observed_scroll_, laid_out);
    const bool hover_changed = UpdateHoveredLink();
    if (laid_out || revealed || scrolled) {
      client_->GeometryChanged();
    }
    if (scrolled) {
      InvalidateSemantics();
    }
    if (appearance_changed) {
      return PaintInvalidation::Both;
    }
    return mode_changed || edited || laid_out || revealed || scrolled || decorations_changed || hover_changed
        ? PaintInvalidation::Foreground : PaintInvalidation::None;
  }

  bool HitTest(ViewNode& node, Point point) const override {
    return node.IsEnabled() && node.ContentBounds().Contains(point);
  }

  bool HoverHitTest(ViewNode& node, Point point) const override { return HitTest(node, point); }
  void OnHover(ViewNode&, const HoverEvent& event) override {
    if (event.type == HoverEventType::Leave) {
      SetLinkHover(std::nullopt, false);
    } else {
      SetLinkHover(event.window_position, hover_modifier_);
    }
  }
  PointerResult OnPointer(ViewNode& node, const PointerEvent& event) override;
  bool OnKey(ViewNode&, const KeyEvent& event) override {
    const bool modified = LinkActivationModifier(event.modifiers);
    SetLinkHover(hover_pointer_, modified);
    if (event.type == KeyEventType::Down && event.key == Key::Enter && modified &&
        editor_->SelectedInlineObject() && ActivateInline(editor_->SelectionOffsets().Range().start)) {
      return true;
    }
    return editor_->IsReadOnly() && client_->HandleTextKey(event) == TextInputKeyResult::Handled;
  }
  FrameResult OnFrame(ViewNode& node, const FrameInfo& frame) override;

  void OnFocusChanged(ViewNode&, bool focused, bool) override {
    blink_start_.reset();
    caret_visible_ = true;
    if (!focused) {
      client_->InvalidateClipboardRequest();
      SetLinkHover(hover_pointer_, false);
    }
    InvalidatePaint();
  }

  void PaintBehindContent(const ViewNode& node, PaintContext& paint) const override {
    paint.DrawRect(node.ContentBounds(), viewport_->style.background.value_or(viewport_->theme.colors.surface));
  }
  void PaintAboveContent(const ViewNode& node, PaintContext& paint) const override;
  void BuildSemantics(SemanticBuilder& builder) const override;
  bool OnSemanticAction(std::uint64_t local_id, const SemanticAction& action) override;

private:
  struct AlignedReveal {
    RichDocument document;
    TextRange range;
    ScrollAlignment alignment;
    float applied_offset;
    std::size_t root_block_index;
  };

  struct LinkPress {
    PointerEvent down;
    std::uint64_t content_revision;
  };

  struct TaskPress {
    std::int64_t pointer_id;
    Point start;
    BlockId item;
    std::uint64_t revision;
    bool moved = false;
  };

  struct ImageResize {
    std::int64_t pointer_id;
    std::uint64_t revision;
    Point start;
    Size original;
    ImageWidthPreview preview;
  };

  void ResetClient();
  bool UpdateScroll(bool focused, TextPosition position, bool edited, bool laid_out);
  void PublishViewportGeometry(ScrollMetrics scroll, bool laid_out = false);
  std::optional<EditorViewportLocation> LocateViewport(const RichDocument& document, float y) const;
  bool RevealText(const RichDocument& document, TextRange range, std::optional<ScrollAlignment> alignment);
  bool ScrollTable(std::size_t table, float delta);
  bool UpdateDecorations();
  void PaintDecorations(PaintContext& paint, const EditorLayout::Row& row, std::size_t index, bool behind) const;
  std::optional<std::size_t> CodeHeaderAt(Point point) const;
  bool OpenCodeLanguage(std::size_t index);
  bool ActivateInline(TextOffset offset);
  bool ActivateTask(BlockId item);
  void SetLinkHover(std::optional<Point> pointer, bool modifier);
  bool UpdateHoveredLink();
  PointerResult UpdateLinkPress(ViewNode& node, const PointerEvent& event);
  PointerResult UpdateTaskPress(ViewNode& node, const PointerEvent& event);
  PointerResult UpdateImageResize(const PointerEvent& event);
  ViewNode& node_;
  std::shared_ptr<EditorClient> client_;
  std::shared_ptr<EditorSession> editor_;
  std::shared_ptr<EditorViewport> viewport_;
  std::shared_ptr<const EditorKeymap> keymap_;
  std::shared_ptr<const ClipboardAttachmentProvider> clipboard_attachments_;
  std::shared_ptr<EditorViewport::PastePlainTextHandler> paste_plain_text_;
  std::shared_ptr<EditorViewport::ScrollInputHandler> scroll_input_;
  std::shared_ptr<EditorViewport::PointerInputHandler> pointer_input_;
  std::shared_ptr<EditorViewport::RevealTextHandler> reveal_text_;
  std::shared_ptr<EditorViewport::ViewportLocationHandler> viewport_location_;
  std::uint64_t observed_revision_ = 0;
  bool observed_read_only_ = false;
  std::shared_ptr<const DecorationAnalysis> decoration_analysis_;
  std::uint64_t observed_decoration_revision_ = 0;
  std::uint64_t observed_inline_revision_ = 0;
  std::uint64_t observed_image_revision_ = 0;
  mutable std::optional<RichDocument> semantic_document_;
  mutable std::string semantic_text_;
  ScrollMetrics observed_scroll_;
  std::optional<AlignedReveal> aligned_reveal_;
  bool focused_ = false;
  bool follow_caret_ = true;
  std::optional<PointerEvent> touch_;
  std::optional<std::size_t> touch_table_;
  float table_drag_x_ = 0.0F;
  std::optional<std::int64_t> drag_id_;
  std::optional<LinkPress> link_press_;
  std::optional<TaskPress> task_press_;
  std::optional<Point> hover_pointer_;
  std::optional<EditorLayout::LinkLocation> hovered_link_;
  bool hover_modifier_ = false;
  std::optional<ImageResize> resize_;
  Point drag_in_viewport_;
  std::optional<double> blink_start_;
  bool caret_visible_ = true;
};

struct Surface {
  using Extension = EditorExtension;
  std::shared_ptr<EditorSession> editor;
  std::shared_ptr<EditorViewport> viewport;
  std::shared_ptr<const EditorKeymap> keymap;
  std::shared_ptr<const ClipboardAttachmentProvider> clipboard_attachments;
  bool operator==(const Surface&) const = default;
};

void EditorExtension::Update(ViewNode& node, const Surface& surface) {
  keymap_ = surface.keymap;
  clipboard_attachments_ = surface.clipboard_attachments;
  if (editor_ == surface.editor && viewport_ == surface.viewport) {
    client_->SetKeymap(keymap_);
    client_->SetClipboardAttachments(clipboard_attachments_);
    return;
  }
  editor_ = surface.editor;
  viewport_ = surface.viewport;
  ResetClient();
  scroll_input_ = std::make_shared<EditorViewport::ScrollInputHandler>([this, &node](const ScrollInputEvent& event) {
    if (event.phase == ScrollPhase::Cancel) {
      return false;
    }
    const bool shift_wheel = event.kind == ScrollInputKind::Wheel && event.delta_x == 0.0F && event.modifiers.shift;
    const float delta = shift_wheel ? event.delta_y : event.delta_x;
    if (delta == 0.0F || (!shift_wheel && std::abs(delta) < std::abs(event.delta_y)) ||
        !client_->HasGeometry()) {
      return false;
    }
    const auto local = node.WindowToLocal(event.position);
    const auto table = local ? client_->Layout().ScrollableTableAt(client_->ContentPoint(*local)) : std::nullopt;
    return table && ScrollTable(*table, delta);
  });
  viewport_->scroll_input = scroll_input_;
  pointer_input_ = std::make_shared<EditorViewport::PointerInputHandler>([this](const PointerEvent& event) {
    if (event.type == PointerEventType::Move && event.pressed_buttons == PointerButton::None &&
        (event.device_kind == PointerDeviceKind::Mouse || event.device_kind == PointerDeviceKind::Pen)) {
      SetLinkHover(event.position, LinkActivationModifier(event.modifiers));
    }
    // Raw pointer input targets the inner view directly. Forward it to the caller's editor binding.
    EmitEvent<ViewEvents::Pointer>(event);
  });
  viewport_->pointer_input = pointer_input_;
  reveal_text_ = std::make_shared<EditorViewport::RevealTextHandler>(
      [this](const RichDocument& document, TextRange range, std::optional<ScrollAlignment> alignment) {
        return RevealText(document, range, alignment);
      });
  viewport_->reveal_text = reveal_text_;
  viewport_location_ = std::make_shared<EditorViewport::ViewportLocationHandler>(
      [this](const RichDocument& document, float y) { return LocateViewport(document, y); });
  viewport_->viewport_location = viewport_location_;
}

void EditorExtension::ResetClient() {
  if (client_) {
    client_->Detach();
  }
  client_ = std::make_shared<EditorClient>(node_, editor_, viewport_, keymap_,
      [this](const ClipboardWriteFailure& failure) { EmitEvent<RichEditorEvents::ClipboardWriteFailed>(failure); });
  client_->SetClipboardAttachments(clipboard_attachments_);
  paste_plain_text_ = std::make_shared<EditorViewport::PastePlainTextHandler>([client = std::weak_ptr(client_)] {
    const auto editor = client.lock();
    return editor && editor->PasteFromClipboard(true);
  });
  viewport_->paste_plain_text = paste_plain_text_;
  if (observed_read_only_ || editor_->IsReadOnly()) {
    client_->WaitForBodyPress();
  }
  touch_.reset();
  touch_table_.reset();
  drag_id_.reset();
  link_press_.reset();
  task_press_.reset();
  hover_pointer_.reset();
  hovered_link_.reset();
  hover_modifier_ = false;
  aligned_reveal_.reset();
  resize_.reset();
  decoration_analysis_.reset();
  focused_ = false;
  follow_caret_ = true;
  blink_start_.reset();
  caret_visible_ = true;
  InvalidatePaint(PaintInvalidation::Both);
  InvalidateSemantics();
}

float OffsetToReveal(const ScrollMetrics& metrics, Rect caret) {
  const float margin = std::clamp((metrics.viewport_extent - caret.height) / 2.0F, 0.0F, 8.0F);
  const float top = caret.y - margin;
  const float bottom = caret.y + caret.height + margin - metrics.viewport_extent;
  return std::clamp(metrics.offset < bottom ? bottom : std::min(metrics.offset, top), 0.0F, metrics.maximum_offset);
}

float OffsetToAlign(const ScrollMetrics& metrics, const EditorLayout& layout, const RichDocument& document,
                    TextRange range, ScrollAlignment alignment) {
  const auto first = layout.Caret(document, {range.start, TextAffinity::Downstream});
  const auto last = layout.Caret(document, {range.end, TextAffinity::Upstream});
  const float top = std::min(first.y, last.y);
  const float bottom = std::max(first.y + first.height, last.y + last.height);
  float offset = top;
  switch (alignment) {
  case ScrollAlignment::Start: break;
  case ScrollAlignment::Center: offset = (top + bottom - metrics.viewport_extent) / 2.0F; break;
  case ScrollAlignment::End: offset = bottom - metrics.viewport_extent; break;
  }
  return std::clamp(offset, 0.0F, metrics.maximum_offset);
}

void EditorExtension::PublishViewportGeometry(ScrollMetrics scroll, bool laid_out) {
  viewport_->geometry = EditorViewport::Geometry{
      scroll, aligned_reveal_ ? std::optional(aligned_reveal_->root_block_index) : std::nullopt,
      viewport_->geometry.Get().layout_revision + laid_out};
}

std::optional<EditorViewportLocation> EditorExtension::LocateViewport(const RichDocument& document, float y) const {
  const auto& geometry = viewport_->geometry.Get();
  const auto& scroll = geometry.scroll;
  const auto& layout = client_->Layout();
  if (!client_->HasGeometry() || !layout.IsCurrent(document) || !viewport_->scroll.IsConnected() ||
      scroll.viewport_extent <= 0.0F) {
    return std::nullopt;
  }
  const auto& rows = layout.Rows();
  const float content_y = scroll.offset + std::clamp(y, 0.0F, scroll.viewport_extent);
  const auto next = std::ranges::upper_bound(rows, content_y, {}, &EditorLayout::Row::Top);
  const auto row = next == rows.begin() ? next : std::prev(next);
  const auto leaf = DocumentAccess::Get(document).index.At(static_cast<std::size_t>(row - rows.begin()));
  return EditorViewportLocation{leaf.path.front(), geometry.revealed_root_block_index,
                                scroll.maximum_offset > 0.0F && scroll.offset >= scroll.maximum_offset};
}

bool EditorExtension::RevealText(const RichDocument& document, TextRange range,
                                 std::optional<ScrollAlignment> alignment) {
  const auto metrics = viewport_->scroll.Metrics();
  if (!client_->HasGeometry() || !DocumentAccess::Same(document, editor_->VisibleDocument()) ||
      metrics.viewport_extent <= 0.0F) {
    return false;
  }
  auto& layout = client_->Layout();
  const TextPosition position{range.start, TextAffinity::Downstream};
  const float next = alignment ? OffsetToAlign(metrics, layout, document, range, *alignment)
                               : OffsetToReveal(metrics, layout.Caret(document, position));
  // A new reveal stops retained momentum even when both targets clamp to the same offset.
  if (!viewport_->scroll.ScrollTo(next)) {
    return false;
  }
  const bool table_moved = layout.RevealCaret(document, position);
  const auto applied = viewport_->scroll.Metrics();
  follow_caret_ = false;
  aligned_reveal_.reset();
  if (alignment) {
    const auto leaf = DocumentAccess::Get(document).index.At(LeafIndex(document, range.start));
    aligned_reveal_ = AlignedReveal{document, range, *alignment, applied.offset, leaf.path.front()};
  }
  PublishViewportGeometry(applied);
  if (table_moved) {
    client_->GeometryChanged();
    InvalidatePaint(PaintInvalidation::Foreground);
    InvalidateSemantics();
  }
  return true;
}

bool EditorExtension::UpdateScroll(bool focused, TextPosition position, bool edited, bool laid_out) {
  auto metrics = viewport_->scroll.Metrics();
  const auto& document = editor_->VisibleDocument();
  const bool focus_gained = focused && !focused_;
  focused_ = focused;
  if (aligned_reveal_ && (!DocumentAccess::Same(aligned_reveal_->document, document) ||
      metrics.offset != std::min(aligned_reveal_->applied_offset, metrics.maximum_offset))) {
    aligned_reveal_.reset();
  }
  if (task_press_) {
    // A mouse press can focus the editor before the checkbox activates on release.
    follow_caret_ = false;
  } else if (edited || focus_gained) {
    follow_caret_ = !aligned_reveal_;
  } else if (metrics.offset != std::min(observed_scroll_.offset, metrics.maximum_offset)) {
    // A deliberate scroll takes over from the caret. A layout clamp alone keeps the current mode.
    follow_caret_ = false;
  }
  const bool extent_changed = metrics.content_extent != observed_scroll_.content_extent ||
      metrics.viewport_extent != observed_scroll_.viewport_extent;
  // Keep the explicit target aligned when the viewport or document geometry changes.
  if (!task_press_ && aligned_reveal_ && (laid_out || extent_changed) && metrics.viewport_extent > 0.0F) {
    const float offset = OffsetToAlign(metrics, client_->Layout(), document, aligned_reveal_->range,
                                       aligned_reveal_->alignment);
    if (offset != metrics.offset && viewport_->scroll.ScrollTo(offset)) {
      metrics = viewport_->scroll.Metrics();
    }
    aligned_reveal_->applied_offset = metrics.offset;
  }
  const bool reveal_caret = !task_press_ && (edited || (follow_caret_ && (focus_gained || laid_out || extent_changed)));
  if (focused && reveal_caret &&
      metrics.viewport_extent > 0.0F && !editor_->SelectedAtomicBlock()) {
    const auto caret = client_->Layout().Caret(document, position);
    const float offset = OffsetToReveal(metrics, caret);
    if (offset != metrics.offset && viewport_->scroll.ScrollTo(offset)) {
      metrics = viewport_->scroll.Metrics();
      aligned_reveal_.reset();
      follow_caret_ = true;
    }
  }
  const bool scrolled = metrics.offset != observed_scroll_.offset;
  observed_scroll_ = metrics;
  return scrolled;
}

bool EditorExtension::ScrollTable(std::size_t table, float delta) {
  if (!client_->Layout().ScrollTable(table, delta)) {
    return false;
  }
  client_->GeometryChanged();
  InvalidatePaint(PaintInvalidation::Foreground);
  return true;
}

NodeExtension::PointerResult EditorExtension::UpdateImageResize(const PointerEvent& event) {
  if (resize_->pointer_id != event.pointer_id) {
    return PointerResult::Ignored;
  }
  if (event.type == PointerEventType::Cancel || resize_->revision != editor_->Revision()) {
    resize_.reset();
    InvalidatePaint();
    return PointerResult::Handled;
  }
  if (event.type == PointerEventType::Move || event.type == PointerEventType::Up) {
    const auto delta = event.position - resize_->start;
    const auto size = resize_->original;
    // Project the pointer motion onto the image diagonal so both axes contribute to the proportional resize.
    const double ratio = static_cast<double>(size.height) / size.width;
    const double proposed = size.width + (delta.x + delta.y * ratio) / (1.0 + ratio * ratio);
    const float limit = viewport_->content_width.Get();
    const double minimum = std::min({16.0F, size.width, limit});
    resize_->preview.width = static_cast<float>(std::clamp(proposed, minimum, static_cast<double>(limit)));
    if (event.type == PointerEventType::Up) {
      const float width = resize_->preview.width;
      resize_.reset();
      if (width != size.width) {
        editor_->Execute(ResizeImage{width});
      }
    }
    InvalidatePaint();
  }
  return PointerResult::Handled;
}

std::optional<std::size_t> EditorExtension::CodeHeaderAt(Point point) const {
  if (!client_->HasGeometry() || !node_.ContentBounds().Contains(point)) {
    return std::nullopt;
  }
  const auto& rows = client_->Layout().Rows();
  const auto content_point = client_->ContentPoint(point);
  const auto row = std::ranges::find_if(rows, [&](const EditorLayout::Row& row) {
    return row.code_header && row.code_header->bounds.Contains(content_point);
  });
  return row == rows.end() ? std::nullopt : std::optional(static_cast<std::size_t>(row - rows.begin()));
}

bool EditorExtension::OpenCodeLanguage(std::size_t index) {
  if (editor_->IsReadOnly() || !node_.IsEnabled() || !viewport_->code_language_popup || !viewport_->code_language_anchor) {
    return false;
  }
  const auto& header = client_->Layout().Rows()[index].code_header;
  if (!header) {
    return false;
  }
  const auto bounds = client_->ToNode(header->bounds).Intersection(node_.ContentBounds());
  if (bounds.IsEmpty()) {
    return false;
  }
  const auto& block = DocumentAccess::Get(editor_->VisibleDocument()).index.At(index).block;
  const auto id = DocumentAccess::Id(block);
  const auto generation = editor_->Generation();
  const auto presentation = viewport_->extensions.code_blocks;
  const auto current = CodeLanguageId(block.Data().fence_info,
                                      presentation ? *presentation : DefaultCodeBlockHighlighting());
  const auto theme = viewport_->theme;
  const auto viewport = node_.ContentBounds();
  constexpr float popup_height = 319.0F;
  const float below = viewport.y + viewport.height - bounds.y - bounds.height;
  const bool above = below < popup_height && bounds.y - viewport.y > below;
  client_->SetBlockControlActive(true);
  viewport_->code_language_popup->ShowAtAnchor(*viewport_->code_language_anchor, header->bounds,
      [editor = std::weak_ptr(editor_), viewport = std::weak_ptr(viewport_), presentation, id, generation, current,
       theme, popup_height](PopupContext context) -> View {
        const auto& colors = theme.colors;
        const auto font = Font::FromFamily(theme.typography.family, 14.0F);
        std::vector<View> choices;
        const auto append = [&](const CodeLanguage& language) {
          const bool selected = language.id == current;
          const auto foreground = selected ? colors.on_secondary_container : colors.on_surface;
          choices.push_back(Row {
            Text(std::string(language.label))
                .Style({font.WithWeight(selected ? FontWeight::Medium : FontWeight::Regular), foreground})
                .With(Grow(), Semantics{.hidden = true}),
            Text(selected ? "✓" : "").Style({font, colors.primary}).With(Semantics{.hidden = true}),
          }.OnClick([=] {
              context.Dismiss();
              const auto active_viewport = viewport.lock();
              if (const auto session = editor.lock(); !selected && session && session->Generation() == generation &&
                  active_viewport && active_viewport->extensions.code_blocks == presentation) {
                session->SetCodeLanguage(id, language.id);
              }
            }).With(
                Frame{.height = 44.0F}, Padding(EdgeInsets::Symmetric(10.0F, 0.0F)),
                CrossAlign(CrossAxisAlignment::Center),
                Background(selected ? colors.secondary_container : Color::Transparent()),
                CornerRadius(theme.shapes.small), Focusable{}, PointerCursor(PointerCursorKind::Hand),
                Semantics{.role = SemanticRole::Button, .label = std::string(language.label), .selected = selected}
            ));
        };
        append({"text", "Plain text"});
        const auto& catalog = presentation ? *presentation : DefaultCodeBlockHighlighting();
        for (const auto& language : catalog.languages) {
          if (!language.id.empty() && language.id != "text" && language.id.find_first_of(" \t\r\n") == std::string::npos) {
            append(language);
          }
        }
        auto outline = colors.outline;
        outline.alpha *= 0.25F;
        return Column {
          Text("Code language")
              .Style({font.WithWeight(FontWeight::Bold), colors.on_surface})
              .VerticalAlign(TextVerticalAlign::Center)
              .With(Frame{.height = 42.0F}, Padding(EdgeInsets::Symmetric(16.0F, 0.0F))),
          Divider(),
          ScrollView(Column {std::move(choices)}.With(CrossAlign(CrossAxisAlignment::Stretch)))
              .With(Padding(6.0F), ScrollBar(), Grow()),
        }.With(Frame{.width = 208.0F, .height = popup_height}, CrossAlign(CrossAxisAlignment::Stretch),
               Background(colors.surface_container_low), Border{outline, 1.0F},
               CornerRadius(theme.shapes.medium), Shadow{colors.scrim, {}, 8.0F, 0.0F}, ClipChildren{});
      }, {.placement = {.side = above ? AnchorSide::Above : AnchorSide::Below}, .trap_focus = true});
  return true;
}

bool EditorExtension::ActivateInline(TextOffset offset) {
  const auto object = editor_->InlineObjectAt(offset);
  if (!object) {
    return false;
  }
  editor_->Select({offset, offset + 1});
  EmitEvent<RichEditorEvents::InlineObjectActivated>(*object);
  return true;
}

bool EditorExtension::ActivateTask(BlockId item) {
  if (!node_.IsEnabled() || !editor_->ToggleTaskChecked(item)) {
    return false;
  }
  if (node_.IsFocused()) {
    client_->SetBlockControlActive(true);
  }
  return true;
}

void EditorExtension::SetLinkHover(std::optional<Point> pointer, bool modifier) {
  if (hover_pointer_ != pointer || hover_modifier_ != modifier) {
    hover_pointer_ = pointer;
    hover_modifier_ = modifier;
    if (UpdateHoveredLink()) {
      InvalidatePaint();
    }
  }
}

bool EditorExtension::UpdateHoveredLink() {
  std::optional<EditorLayout::LinkLocation> link;
  if (hover_modifier_ && hover_pointer_ && client_->HasGeometry() && !editor_->CompositionRange()) {
    if (const auto point = node_.WindowToLocal(*hover_pointer_); point && HitTest(node_, *point)) {
      link = client_->LinkAt(*point);
    }
  }
  return std::exchange(hovered_link_, link) != link;
}

NodeExtension::PointerResult EditorExtension::UpdateLinkPress(ViewNode& node, const PointerEvent& event) {
  const auto press = *link_press_;
  if (event.type == PointerEventType::Cancel || !node.IsEnabled() || !client_->HasGeometry() ||
      editor_->ContentRevision() != press.content_revision || editor_->CompositionRange()) {
    link_press_.reset();
    return PointerResult::Handled;
  }
  const auto delta = event.position - press.down.position;
  if (std::hypot(delta.x, delta.y) >= GestureSettings{}.pointer_slop) {
    link_press_.reset();
    if (event.type == PointerEventType::Move) {
      drag_id_ = event.pointer_id;
      drag_in_viewport_ = event.position;
      client_->Select(press.down.position, false);
      client_->Select(event.position, true);
    }
  } else if (event.type == PointerEventType::Up) {
    link_press_.reset();
    if (HitTest(node, event.position)) {
      const auto link = client_->LinkAt(event.position);
      if (link && link == client_->LinkAt(press.down.position)) {
        const auto& index = DocumentAccess::Get(editor_->VisibleDocument()).index;
        const auto activated = index.At(link->row).block.Data().links[link->link_index];
        if (EmitEvent<RichEditorEvents::LinkActivated>(activated).value_or(false)) {
          return PointerResult::Handled;
        }
      }
      client_->Select(event.position, false);
    }
  }
  return PointerResult::Handled;
}

NodeExtension::PointerResult EditorExtension::UpdateTaskPress(ViewNode& node, const PointerEvent& event) {
  if (event.type == PointerEventType::Cancel) {
    task_press_.reset();
    return PointerResult::Ignored;
  }
  auto& press = *task_press_;
  const auto delta = event.position - press.start;
  press.moved |= std::hypot(delta.x, delta.y) >= GestureSettings{}.pointer_slop;
  if (event.type != PointerEventType::Up) {
    return PointerResult::Observe;
  }
  const auto finished = *std::exchange(task_press_, std::nullopt);
  if (!finished.moved && finished.revision == editor_->Revision() && HitTest(node, event.position) &&
      client_->TaskAt(event.position) == finished.item) {
    ActivateTask(finished.item);
  }
  // A checkbox tap supersedes text selection and the pending touch focus request.
  return PointerResult::CancelTarget;
}

NodeExtension::PointerResult EditorExtension::OnPointer(ViewNode& node, const PointerEvent& event) {
  if (resize_) {
    return UpdateImageResize(event);
  }
  if (link_press_ && link_press_->down.pointer_id == event.pointer_id) {
    return UpdateLinkPress(node, event);
  }
  if (task_press_ && task_press_->pointer_id == event.pointer_id) {
    return UpdateTaskPress(node, event);
  }
  const bool primary_down = event.type == PointerEventType::Down &&
      (event.changed_button == PointerButton::Primary || event.changed_button == PointerButton::None);
  if (primary_down) {
    SetLinkHover(std::nullopt, false);
    client_->OnBodyPress();
    if (!editor_->IsReadOnly() && !task_press_ && !event.modifiers.shift) {
      if (const auto item = client_->TaskAt(event.position)) {
        task_press_ = TaskPress{event.pointer_id, event.position, *item, editor_->Revision()};
        return PointerResult::Observe;
      }
    }
  }
  if (primary_down && client_->HasGeometry()) {
    // Keep the keyboard closed before touch selection is resolved on release.
    client_->SetBlockControlActive(CodeHeaderAt(event.position).has_value() ||
        (!event.modifiers.shift && client_->HitsAtomicBlock(event.position)));
  }
  if (primary_down && !editor_->IsReadOnly() && client_->HasGeometry() && !event.modifiers.shift) {
    if (const auto selected = editor_->SelectedImage()) {
      const auto& box = *client_->Layout().Rows()[*selected].image;
      const auto corner = ResizeCorner(box.bounds);
      const Rect hit{corner.x - 18.0F, corner.y - 16.0F, 28.0F, 28.0F};
      if (box.asset.HasValue() && hit.Contains(client_->ContentPoint(event.position))) {
        const auto& leaf = DocumentAccess::Get(editor_->VisibleDocument()).index.At(*selected);
        resize_ = ImageResize{event.pointer_id, editor_->Revision(), event.position,
                              {box.bounds.width, box.bounds.height},
                              {DocumentAccess::Id(leaf.block), box.bounds.width}};
        return PointerResult::Capture;
      }
    }
  }
  if (event.device_kind == PointerDeviceKind::Touch) {
    if (event.type == PointerEventType::Down && !touch_ && client_->HasGeometry()) {
      touch_ = event;
      return PointerResult::Observe;
    }
    if (!touch_ || touch_->pointer_id != event.pointer_id) {
      return PointerResult::Ignored;
    }
    if (touch_table_) {
      if (event.type == PointerEventType::Move) {
        ScrollTable(*touch_table_, table_drag_x_ - event.position.x);
        table_drag_x_ = event.position.x;
      } else if (event.type == PointerEventType::Cancel || event.type == PointerEventType::Up) {
        touch_.reset();
        touch_table_.reset();
      }
      return PointerResult::Handled;
    }
    const auto delta = event.position - touch_->position;
    if (event.type == PointerEventType::Move && client_->HasGeometry() &&
        std::abs(delta.x) > std::abs(delta.y) && std::abs(delta.x) >= GestureSettings{}.pointer_slop) {
      const auto table = client_->Layout().ScrollableTableAt(client_->ContentPoint(touch_->position));
      if (table && ScrollTable(*table, -delta.x)) {
        touch_table_ = table;
        table_drag_x_ = event.position.x;
        return PointerResult::CancelTarget;
      }
    }
    if (event.type == PointerEventType::Cancel ||
        std::max(std::abs(delta.x), std::abs(delta.y)) >= GestureSettings{}.pointer_slop) {
      touch_.reset();
      return PointerResult::Ignored;
    }
    if (event.type == PointerEventType::Up) {
      const auto start = touch_->position;
      touch_.reset();
      if (client_->HasGeometry() && HitTest(node, event.position)) {
        if (const auto header = CodeHeaderAt(start); header && header == CodeHeaderAt(event.position) &&
            OpenCodeLanguage(*header)) {
          return PointerResult::Handled;
        }
        client_->Select(event.position, event.modifiers.shift);
        return PointerResult::Handled;
      }
      return PointerResult::Ignored;
    }
    return PointerResult::Observe;
  }

  if (primary_down && client_->HasGeometry()) {
    if (event.modifiers.meta || event.modifiers.control) {
      if (const auto object = client_->InlineAt(event.position); object && ActivateInline(*object)) {
        return PointerResult::Handled;
      }
      if (LinkActivationModifier(event.modifiers) && !editor_->CompositionRange() &&
          client_->LinkAt(event.position)) {
        link_press_ = LinkPress{event, editor_->ContentRevision()};
        return PointerResult::Capture;
      }
    }
    if (const auto header = CodeHeaderAt(event.position); header && OpenCodeLanguage(*header)) {
      return PointerResult::Handled;
    }
    drag_id_ = event.pointer_id;
    drag_in_viewport_ = event.position;
    client_->Select(event.position, event.modifiers.shift);
    return PointerResult::Capture;
  }
  if (drag_id_ == event.pointer_id) {
    if (event.type == PointerEventType::Move && client_->HasGeometry()) {
      drag_in_viewport_ = event.position;
      client_->Select(event.position, true);
      return PointerResult::Handled;
    }
    if (event.type == PointerEventType::Up || event.type == PointerEventType::Cancel) {
      drag_id_.reset();
    }
  }
  return PointerResult::Ignored;
}

NodeExtension::FrameResult EditorExtension::OnFrame(ViewNode& node, const FrameInfo& frame) {
  bool scrolling = false;
  if (drag_id_ && client_->HasGeometry() && node.IsEnabled()) {
    const auto metrics = viewport_->scroll.Metrics();
    const float y = drag_in_viewport_.y - node.ContentBounds().y;
    const float over = y < 0 ? y : y > metrics.viewport_extent ? y - metrics.viewport_extent : 0;
    if ((over < 0 && metrics.offset > 0) || (over > 0 && metrics.offset < metrics.maximum_offset)) {
      const auto delta = std::clamp(over * 8.0F, -650.0F, 650.0F) * static_cast<float>(frame.delta_time);
      scrolling = viewport_->scroll.ScrollBy(delta);
      client_->Select(drag_in_viewport_, true);
    }
  }
  if (editor_->IsReadOnly() || !node.IsFocused() || frame.reduced_motion || editor_->CompositionRange() ||
      !editor_->SelectionOffsets().IsCollapsed()) {
    return {.needs_frame = scrolling};
  }
  blink_start_ = blink_start_.value_or(frame.timestamp);
  constexpr double interval = 0.5;
  const double elapsed = frame.timestamp - *blink_start_;
  const bool next = std::fmod(elapsed, interval * 2) < interval;
  if (caret_visible_ != next) {
    caret_visible_ = next;
    InvalidatePaint();
  }
  return {.needs_frame = scrolling, .wake_after = interval - std::fmod(elapsed, interval)};
}

void PaintTables(PaintContext& paint, const EditorLayout& layout, Rect visible) {
  const auto& colors = layout.Theme().colors;
  auto rule = colors.outline;
  rule.alpha *= 0.55F;
  const auto& tables = layout.Tables();
  const auto first = std::ranges::lower_bound(tables, visible.y, {}, [](const EditorLayout::TableGrid& table) {
    return table.viewport.y + table.viewport.height;
  });
  const auto [first_row, last_row] = layout.VisibleRows(visible.y, visible.y + visible.height);
  for (auto current = first; current != tables.end() && current->viewport.y <= visible.y + visible.height; ++current) {
    const auto& table = *current;
    const auto& bounds = table.viewport;
    if (!bounds.Intersects(visible)) {
      continue;
    }
    const auto& rows = layout.Rows();
    const float right = bounds.x + bounds.width;
    const float bottom = bounds.y + bounds.height;
    paint.PushClip(bounds);
    if (table.has_header) {
      paint.DrawRect({bounds.x, bounds.y, bounds.width, rows[table.first].Bottom() - bounds.y},
                     colors.surface_container_highest);
    }
    const auto start = std::max<std::size_t>(1, (std::max(first_row, table.first) - table.first) / table.columns);
    const auto stop = std::min(table.rows, (last_row - table.first + table.columns - 1) / table.columns);
    for (auto row = start; row < stop; ++row) {
      const float y = rows[table.first + row * table.columns].Top();
      if (y >= visible.y && y < visible.y + visible.height) {
        paint.DrawRect({bounds.x, y - 0.5F, bounds.width, 1.0F}, rule);
      }
    }
    for (std::size_t column = 1; column < table.columns; ++column) {
      const float x = bounds.x + static_cast<float>(column) * table.column_width - table.offset;
      if (x > bounds.x && x < right) {
        paint.DrawRect({x - 0.5F, bounds.y, 1.0F, bounds.height}, rule);
      }
    }
    paint.DrawRect({bounds.x, bounds.y, bounds.width, 1.0F}, rule);
    paint.DrawRect({bounds.x, bottom - 1.0F, bounds.width, 1.0F}, rule);
    paint.DrawRect({bounds.x, bounds.y, 1.0F, bounds.height}, rule);
    paint.DrawRect({right - 1.0F, bounds.y, 1.0F, bounds.height}, rule);
    if (table.MaxOffset() > 0.0F) {
      const float thumb = std::min(bounds.width, std::max(16.0F, bounds.width * bounds.width / table.Width()));
      const float x = bounds.x + (bounds.width - thumb) * table.offset / table.MaxOffset();
      paint.DrawRect({x, bottom - 3.0F, thumb, 2.0F}, rule, CornerRadii{1.0F});
    }
    paint.PopClip();
  }
}

bool EditorExtension::UpdateDecorations() {
  const auto revision = viewport_->decoration_revision.Get();
  const auto& analysis = viewport_->decoration_analysis;
  const bool changed = decoration_analysis_ != analysis || observed_decoration_revision_ != revision;
  decoration_analysis_ = analysis;
  observed_decoration_revision_ = revision;
  return changed;
}

void EditorExtension::PaintDecorations(PaintContext& paint, const EditorLayout::Row& row, std::size_t index,
                                       bool behind) const {
  const auto& analysis = decoration_analysis_;
  if (!analysis || analysis->generation != editor_->Generation()) {
    return;
  }

  const auto& document = editor_->VisibleDocument();
  const bool matches_document = DocumentAccess::Same(analysis->document, document);
  const auto& block = DocumentAccess::Get(document).index.At(index).block;
  const auto id = DocumentAccess::Id(block);
  for (const auto& layer : analysis->layers) {
    const auto entry = layer->blocks.find(id);
    if (entry == layer->blocks.end() || entry->second.block != block ||
        (!matches_document && layer->provider->scope == DecorationScope::Document)) {
      continue;
    }
    for (const auto& decoration : entry->second.ranges) {
      if ((decoration.kind == DecorationKind::Background) != behind) {
        continue;
      }
      for (auto fragment : client_->Layout().TextFragments(row, decoration.range)) {
        switch (decoration.kind) {
        case DecorationKind::Background:
          paint.DrawRect(fragment, decoration.color, CornerRadii{3.0F});
          break;
        case DecorationKind::Underline:
          paint.DrawRect({fragment.x, fragment.y + fragment.height - 1.0F, fragment.width, 1.0F}, decoration.color);
          break;
        case DecorationKind::Outline:
          paint.DrawBorder(fragment, decoration.color, StrokeStyle{.width = 1.0F});
          break;
        }
      }
    }
  }
}

void EditorExtension::PaintAboveContent(const ViewNode& node, PaintContext& paint) const {
  if (!client_->HasGeometry()) {
    return;
  }
  const auto& document = editor_->VisibleDocument();
  const auto& layout = client_->Layout();
  const auto& style = layout.Style();
  const auto& colors = layout.Theme().colors;
  const auto accent = layout.AccentColor();
  const auto bounds = node.ContentBounds();
  const auto scroll = viewport_->scroll.Metrics();
  paint.PushClip(bounds);
  paint.PushTransform({.translate_x = bounds.x, .translate_y = bounds.y - scroll.offset});
  const Rect visible{0.0F, scroll.offset, bounds.width, bounds.height};
  const auto quote_color = style.quote_rule_color.value_or(colors.outline);
  const auto [first, last] = layout.VisibleRows(scroll.offset - style.block_spacing,
                                               scroll.offset + bounds.height + style.block_spacing);
  std::vector<std::size_t> quote_rules;
  for (auto i = first; i < last; ++i) {
    const auto& rules = layout.Rows()[i].quote_rules;
    quote_rules.insert(quote_rules.end(), rules.begin(), rules.end());
  }
  std::ranges::sort(quote_rules);
  const auto duplicates = std::ranges::unique(quote_rules);
  quote_rules.erase(duplicates.begin(), duplicates.end());
  for (const auto index : quote_rules) {
    const auto& rule = layout.QuoteRules()[index];
    if (rule.Intersects(visible)) {
      paint.DrawRect(rule, quote_color, CornerRadii{rule.width / 2.0F});
    }
  }
  PaintTables(paint, layout, visible);
  for (auto index = first; index < last; ++index) {
    const auto& row = layout.Rows()[index];
    if (row.custom) {
      const auto& box = *row.custom;
      paint.DrawRect(box.bounds, colors.surface_container_low, CornerRadii{8.0F});
      paint.PushClip(box.bounds);
      if (box.graphic) {
        std::visit([&](const auto& asset) { paint.DrawImage(asset, box.content); }, *box.graphic);
      } else if (box.fallback) {
        paint.PushClip(box.content);
        paint.DrawText({box.content.x, box.content.y}, *box.fallback);
        paint.PopClip();
      }
      paint.PopClip();
      continue;
    }
    if (row.image) {
      const auto& image = *row.image;
      if (image.asset.HasValue()) {
        paint.DrawImage(image.asset, image.bounds);
      } else {
        paint.DrawRect(image.bounds, colors.surface_container_highest, CornerRadii{8.0F});
        paint.DrawText(image.bounds, image.label, {layout.MarkerStyle().font, colors.on_surface_variant},
                       {.align = TextAlign::Center, .vertical_align = TextVerticalAlign::Center});
      }
      continue;
    }
    if (row.cell) {
      const auto cell = layout.VisibleCell(row);
      if (cell.IsEmpty()) {
        continue;
      }
      paint.PushClip(cell);
    }
    const auto origin = layout.Origin(row);
    if (row.code_bounds && !row.code_bounds->IsEmpty()) {
      paint.DrawRect(*row.code_bounds, style.code_block_background.value_or(colors.surface_container_highest),
                     CornerRadii{style.code_block_corner_radius});
    }
    if (row.code_header && row.code_header->bounds.width >= 34.0F) {
      const auto& header = *row.code_header;
      const auto& box = header.bounds;
      paint.DrawRect({box.x, box.y + 6.0F, box.width, box.height - 12.0F},
                     colors.surface_container_highest, CornerRadii{layout.Theme().shapes.small});
      paint.DrawText({box.x + 8.0F, box.y, box.width - 30.0F, box.height}, header.label, header.style,
                     {.vertical_align = TextVerticalAlign::Center, .wrap = TextWrap::NoWrap});
      if (!editor_->IsReadOnly()) {
        const Point tip{box.x + box.width - 12.0F, box.y + box.height / 2.0F + 2.0F};
        paint.DrawLine({tip.x - 3.0F, tip.y - 3.0F}, tip, header.style.foreground, StrokeStyle{.width = 1.25F});
        paint.DrawLine(tip, {tip.x + 3.0F, tip.y - 3.0F}, header.style.foreground, StrokeStyle{.width = 1.25F});
      }
    }
    for (const auto& marker : row.markers) {
      if (!marker.text.empty()) {
        paint.DrawText(marker.bounds, marker.text, layout.MarkerStyle(),
                       {.align = marker.alignment, .vertical_align = TextVerticalAlign::Center, .wrap = TextWrap::NoWrap});
      }
      if (marker.task) {
        const auto& bounds = marker.task->bounds;
        const float side = std::min(bounds.width * 0.62F, bounds.height * 0.72F);
        const Rect box{bounds.x + (bounds.width - side) / 2.0F, bounds.y + (bounds.height - side) / 2.0F,
                       side, side};
        const CornerRadii corners{side * 0.22F};
        if (marker.task->checked) {
          paint.DrawRect(box, accent, corners);
          const Point start{box.x + side * 0.23F, box.y + side * 0.51F};
          const Point middle{box.x + side * 0.42F, box.y + side * 0.69F};
          const Point end{box.x + side * 0.77F, box.y + side * 0.33F};
          const StrokeStyle stroke{.width = side * 0.115F, .cap = StrokeCap::Round};
          paint.DrawLine(start, middle, colors.on_primary, stroke);
          paint.DrawLine(middle, end, colors.on_primary, stroke);
        } else {
          paint.DrawBorder(box, layout.MarkerStyle().foreground, {.width = side * 0.085F}, corners);
        }
      }
    }
    if (const auto& rule = row.thematic_break) {
      paint.DrawRect({rule->x, rule->y + rule->height / 2.0F - 1.0F, rule->width, 2.0F},
                     colors.outline, CornerRadii{1.0F});
      continue;
    }
    for (const auto& fill : row.inline_backgrounds) {
      paint.DrawRect(AtOrigin(fill.bounds, origin), fill.color, CornerRadii{fill.corner_radius});
    }
    PaintDecorations(paint, row, index, true);
    layout.PaintText(paint, index, hovered_link_);
    for (const auto& object : row.inline_objects) {
      const auto rect = AtOrigin(object.bounds, origin);
      if (rect.IsEmpty()) {
        continue;
      }
      if (object.graphic) {
        std::visit([&](const auto& asset) { paint.DrawImage(asset, rect); }, *object.graphic);
      } else if (object.fallback) {
        paint.PushClip(rect);
        paint.DrawText({rect.x, rect.y}, *object.fallback);
        paint.PopClip();
      }
    }
    PaintDecorations(paint, row, index, false);
    if (row.cell) {
      paint.PopClip();
    }
  }
  const auto selection = editor_->SelectionOffsets();
  if (const auto selected = editor_->SelectedImage()) {
    const auto& image = *layout.Rows()[*selected].image;
    const auto corner = ResizeCorner(image.bounds);
    const Point top_left{image.bounds.x, image.bounds.y};
    const Point top_right{corner.x, top_left.y};
    const Point bottom_left{top_left.x, corner.y};
    const StrokeStyle stroke{.width = 1.5F};
    paint.DrawLine(top_left, top_right, accent, stroke);
    paint.DrawLine(top_right, corner, accent, stroke);
    paint.DrawLine(corner, bottom_left, accent, stroke);
    paint.DrawLine(bottom_left, top_left, accent, stroke);
    if (image.asset.HasValue() && !editor_->IsReadOnly()) {
      paint.DrawRect({corner.x - 6.0F, corner.y - 6.0F, 12.0F, 12.0F}, colors.surface, CornerRadii{3.0F});
      paint.DrawRect({corner.x - 4.5F, corner.y - 4.5F, 9.0F, 9.0F}, accent, CornerRadii{2.0F});
    }
  } else {
    auto selection_color = accent;
    selection_color.alpha *= node.IsFocused() ? 0.27F : 0.16F;
    for (const auto& rect : layout.Ranges(document, selection.Range(), visible)) {
      paint.DrawRect(rect, selection_color);
    }
  }
  if (const auto composition = editor_->CompositionRange()) {
    for (const auto& rect : layout.Ranges(document, *composition, visible)) {
      paint.DrawRect({rect.x, rect.y + rect.height - 1.5F, rect.width, 1.5F}, accent);
    }
  }
  if (!editor_->IsReadOnly() && node.IsFocused() && selection.IsCollapsed() &&
      (caret_visible_ || editor_->CompositionRange())) {
    auto caret = layout.Caret(document, {selection.active, selection.affinity});
    caret.width = 1.5F;
    const auto& row = layout.Rows()[LeafIndex(document, selection.active)];
    if (row.cell) {
      caret = caret.Intersection(layout.VisibleCell(row));
    }
    if (!caret.IsEmpty()) {
      paint.DrawRect(caret, accent);
    }
  }
  paint.PopTransform();
  paint.PopClip();
}

void EditorExtension::BuildSemantics(SemanticBuilder& builder) const {
  const auto& document = editor_->VisibleDocument();
  const bool read_only = editor_->IsReadOnly();
  if (!semantic_document_ || !DocumentAccess::Same(*semantic_document_, document)) {
    semantic_text_ = TextSlice(document, {0, DocumentAccess::Get(document).index.Length()});
    semantic_document_ = document;
  }
  builder.SetOwner({.role = SemanticRole::TextField, .label = "Document",
                    .value = semantic_text_,
                    .read_only = read_only,
                    .text_selection = editor_->SelectionOffsets().Range()});
  if (!read_only) {
    builder.AddAction(0, SemanticActionKind::SetText);
  }
  builder.AddAction(0, SemanticActionKind::SetSelection);
  if (client_->HasGeometry()) {
    const auto& leaves = DocumentAccess::Get(document).index;
    const auto& rows = client_->Layout().Rows();
    const bool task_enabled = !read_only && !editor_->CompositionRange();
    for (const auto i : client_->Layout().SemanticRows()) {
      const auto& row = rows[i];
      for (const auto& marker : row.markers) {
        if (marker.task) {
          const auto& task = *marker.task;
          builder.AddChild(task.item, client_->ToNode(task.bounds),
                           {.role = SemanticRole::Checkbox, .label = task.label.empty() ? "Task item" : task.label,
                            .checked = task.checked ? SemanticCheckedState::Checked : SemanticCheckedState::Unchecked},
                           task_enabled);
          if (task_enabled) {
            builder.AddAction(task.item, SemanticActionKind::Activate);
          }
        }
      }
      for (const auto& object : row.inline_objects) {
        auto bounds = AtOrigin(object.bounds, client_->Layout().Origin(row));
        if (row.cell) {
          bounds = bounds.Intersection(client_->Layout().VisibleCell(row));
        }
        if (!bounds.IsEmpty()) {
          const auto id = inline_semantic_id | object.id;
          builder.AddChild(id, client_->ToNode(bounds),
                           {.role = SemanticRole::Button, .label = object.label}, true);
          builder.AddAction(id, SemanticActionKind::Activate);
        }
      }
      if (rows[i].image) {
        const auto& image = *rows[i].image;
        builder.AddChild(DocumentAccess::Id(leaves.At(i).block), client_->ToNode(image.bounds),
                         {.role = SemanticRole::Image, .label = image.label}, true);
      } else if (const auto& custom = rows[i].custom) {
        builder.AddChild(DocumentAccess::Id(leaves.At(i).block), client_->ToNode(custom->bounds),
                         {.role = SemanticRole::Text, .label = custom->label}, true);
      } else if (const auto& header = rows[i].code_header) {
        const auto id = DocumentAccess::Id(leaves.At(i).block);
        builder.AddChild(id, client_->ToNode(header->bounds),
                         {.role = read_only ? SemanticRole::Text : SemanticRole::Button,
                          .label = "Code language, " + header->label}, true);
        if (!read_only) {
          builder.AddAction(id, SemanticActionKind::Activate);
        }
      }
    }
  }
}

bool EditorExtension::OnSemanticAction(std::uint64_t local_id, const SemanticAction& action) {
  if (local_id != 0) {
    if (action.kind == SemanticActionKind::Activate && client_->HasGeometry()) {
      const auto& index = DocumentAccess::Get(editor_->VisibleDocument()).index;
      if (local_id & inline_semantic_id) {
        const auto& rows = client_->Layout().Rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
          const auto& objects = rows[i].inline_objects;
          const auto found = std::ranges::find(objects, local_id & ~inline_semantic_id, &EditorLayout::InlineBox::id);
          if (found != objects.end()) {
            return ActivateInline(index.At(i).start + found->offset);
          }
        }
        return false;
      }
      if (const auto found = index.IndexOf(local_id)) {
        return OpenCodeLanguage(*found);
      }
      return ActivateTask(local_id);
    }
    return false;
  }
  if (action.kind == SemanticActionKind::SetSelection) {
    if (const auto* range = std::get_if<TextRange>(&action.value)) {
      return editor_->Select({range->start, range->end});
    }
  }
  if (action.kind == SemanticActionKind::SetText && !editor_->IsReadOnly()) {
    if (const auto* text = std::get_if<std::string>(&action.value)) {
      editor_->FinishComposition();
      const auto length = DocumentAccess::Get(editor_->VisibleDocument()).index.Length();
      const TextInputCommand command{.kind = TextInputCommandKind::CommitText, .target = TextRange{0, length},
                                     .text = *text};
      return editor_->Apply(std::span(&command, 1));
    }
  }
  return false;
}

[[huxerui::composable]]
View EditorContent(std::shared_ptr<EditorSession> editor, std::shared_ptr<EditorViewport> viewport,
                   RichEditorOptions options) {
  (void)editor->Observe();
  viewport->theme = UseTheme();
  viewport->style = std::move(options.style);
  viewport->document_directory = options.document_directory;
  viewport->extensions = {.image_resolver = options.extensions.image_resolver,
                          .code_blocks = options.extensions.code_blocks,
                          .custom_blocks = options.extensions.custom_blocks,
                          .inline_objects = options.extensions.inline_objects};
  viewport->locale = UseEnvironment<Locale>().LanguageTag();
  viewport->code_language_popup = UsePopup();
  const auto code_language_anchor = UseViewHandle();
  viewport->code_language_anchor = code_language_anchor;
  const auto tasks = UseTaskScope();
  viewport->clipboard = UseApplication().Clipboard();
  viewport->clipboard_tasks = tasks;
  ScheduleDecorations(editor, viewport, tasks, options.extensions.decorations);
  ScheduleInlineObjects(editor, viewport, tasks, options.document_directory);
  const auto generation = editor->Generation();
  auto resolver = viewport->extensions.image_resolver;
  const auto directory = resolver ? std::nullopt : options.document_directory;
  if (directory) {
    resolver = viewport->image_directory == directory ? viewport->image_resolver
        : std::make_shared<const ImageResolver>([directory = *directory](std::string source) {
            return ResolveImageFile(directory, std::move(source));
          });
  }
  viewport->image_directory = directory;
  if (viewport->image_generation != generation || viewport->image_resolver != resolver) {
    viewport->images.clear();
    viewport->image_generation = generation;
    viewport->image_resolver = resolver;
    viewport->image_revision = viewport->image_revision.Get() + 1;
  }
  (void)viewport->image_revision.Get();
  std::vector<std::string> sources;
  if (resolver && *resolver) {
    for (const auto& block : editor->VisibleDocument().Blocks()) {
      if (const auto& image = block.Data().image) {
        sources.push_back(image->source);
      }
    }
    DocumentAccess::Get(editor->VisibleDocument()).index.VisitInlineBlocks([&](const Block& block) {
      for (const auto& object : block.Data().inline_objects) {
        if (object.data.type == inline_image_type && object.data.attachments.size() == 1) {
          sources.push_back(object.data.attachments.front().source);
        }
      }
    });
    std::ranges::sort(sources);
    sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
  }
  Lifecycle([=] {
    std::erase_if(viewport->images, [&](const auto& entry) {
      return !std::ranges::binary_search(sources, entry.first);
    });
    std::vector<TaskHandle> requests;
    for (const auto& source : sources) {
      if (viewport->images.contains(source)) {
        continue;
      }
      requests.push_back(tasks.Launch([=]() -> Task<void> {
        ImageAsset asset;
        try {
          auto result = co_await (*resolver)(source);
          if (result.Succeeded()) {
            asset = std::move(result.Value());
          }
        } catch (const std::exception&) {
          // Keep the placeholder if the application fails to resolve this reference.
        }
        if (editor->Generation() == generation && viewport->image_resolver == resolver) {
          viewport->images.insert_or_assign(source, std::move(asset));
          viewport->image_revision = viewport->image_revision.Get() + 1;
        }
      }));
    }
    return [requests = std::move(requests)] {
      for (const auto& request : requests) {
        request.Cancel();
      }
    };
  }, generation, resolver, sources);
  return Canvas([](PaintContext&, Size) {}).With(Frame{.width = 640.0F, .height = viewport->height.Get()},
                                                code_language_anchor);
}

View EditorView(std::shared_ptr<EditorSession> editor, std::shared_ptr<EditorViewport> viewport,
                RichEditorOptions options) {
  // Keep the text input owner outside the scroll node so the editor can reveal the caret only when needed.
  auto keymap = std::move(options.keymap);
  auto clipboard_attachments = std::move(options.clipboard_attachments);
  const auto content = ScrollView(EditorContent(editor, viewport, std::move(options)))
      .Controller(viewport->scroll)
      .On<ViewEvents::ScrollInput>([viewport](const ScrollInputEvent& event) {
        const auto handler = viewport->scroll_input.lock();
        return handler && (*handler)(event);
      })
      .On<ViewEvents::Pointer>([viewport](const PointerEvent& event) {
        if (const auto handler = viewport->pointer_input.lock()) {
          (*handler)(event);
        }
      })
      .With(ScrollBar(), Grow());
  auto surface = Surface{std::move(editor), viewport, std::move(keymap), std::move(clipboard_attachments)};
  return Column {
    content,
  }.On<ViewEvents::KeyIntercept>([viewport = std::move(viewport)](const KeyEvent& event) {
    const auto modifiers = event.modifiers;
    if (event.type != KeyEventType::Down || event.key != Key::V || !modifiers.shift || modifiers.alt ||
        !(modifiers.control || modifiers.meta)) {
      return false;
    }
    if (const auto paste = viewport->paste_plain_text.lock(); paste && !event.repeat) {
      (*paste)();
    }
    return true;
  }).With(CrossAlign(CrossAxisAlignment::Stretch), Focusable{}, std::move(surface));
}

} // namespace
} // namespace detail

View RichEditor(RichEditorController editor, RichEditorOptions options) {
  return detail::EditorView(std::move(editor.session_), std::move(editor.viewport_), std::move(options));
}

} // namespace huxerui::richeditor
