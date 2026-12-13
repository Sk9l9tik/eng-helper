#include <QAudioOutput>
#include <QEventLoop>
#include <QMediaPlayer>
#include <QRegularExpression>
#include <QSvgRenderer>
#include <QTextDocument>
#include <QTimer>
#include <QUrl>

#include <mutex>
#include <numeric>
#include <set>
#include <unordered_map>

#include "UI.h"


namespace {

const char* kPopupStyle = R"(
#popup { background-color: rgba(28, 28, 32, 245); border: 1px solid #3a3a42; border-radius: 8px; }
QLabel { color: #e6e6e6; background: transparent; font-size: 15px; }
#caption { color: #8a8a93; font-size: 12px; }
#captionLine { background-color: #44444c; }
#word { color: white; font-size: 22px; font-weight: 600; }
#ipa { color: #8a8a93; font-size: 14px; }
#chip { color: #c8c8d0; background-color: #2e2e35; border: 1px solid #3a3a42; border-radius: 3px; padding: 0px 4px; font-size: 12px; }
#level { color: white; border-radius: 3px; padding: 0px 4px; font-size: 12px; font-weight: 600; }
#speak { background: transparent; border: none; border-radius: 4px; padding: 0px; }
#speak:hover { background-color: #34343c; }
#definition { color: #e6e6e6; font-size: 16px; }
#synonyms { color: #8a8a93; font-size: 14px; }
#component { background-color: #2a2a30; border: 1px solid #34343c; border-radius: 6px; padding: 4px 10px; }
#translation { color: #b8b8c0; }
#anki { color: #e6e6e6; background-color: #34343c; border: 1px solid #4a4a54; border-radius: 4px; padding: 2px 8px; font-size: 12px; }
#anki:hover { background-color: #44444c; }
#anki:disabled { color: #8a8a93; }
)";

const char* kWordStyle =
    "QPushButton { background-color: transparent; border: 1px solid rgba(255, "
    "255, 0, 170); }"
    "QPushButton:hover { background-color: rgba(255, 255, 0, 50); }";
// the daemon's scanner (see draw_interface): only the selected word is seen
const char* kHiddenWordStyle =
    "QPushButton { background-color: transparent; border: none; }";
const char* kSelectedWordStyle =
    "QPushButton { background-color: rgba(229, 193, 0, 110); border: 1px solid "
    "rgb(229, 193, 0); }";

struct ExpressionMatch {
  std::optional<DictEntry> entry;
  std::string phrase;
  size_t start, length;
  std::string lemma;
};

std::optional<ExpressionMatch> find_expression(
    Dictionary& dictionary, Lexicon& lexicon,
    const std::vector<std::string>& words, size_t selected) {
  std::vector<std::optional<std::string>> lemmas(words.size());
  for (size_t length = words.size(); length >= 2; --length)
    for (size_t start = 0; start + length <= words.size(); ++start) {
      if (selected < start || selected >= start + length)
        continue;
      std::string candidate;
      for (size_t k = start; k < start + length; ++k)
        candidate += (k == start ? "" : " ") + words[k];
      candidate = Dictionary::strip_punct(candidate);
      auto match = dictionary.lookup(candidate);
      if (match || lexicon.lookup_expression(candidate))
        return ExpressionMatch{std::move(match), candidate, start, length};
      const std::string first = Dictionary::strip_punct(words[start]);
      if (!lemmas[start]) {
        const auto first_entry = dictionary.lookup(first);
        lemmas[start] = lexicon.lookup(
            first, start ? Dictionary::strip_punct(words[start - 1]) : "",
            first_entry ? first_entry->headword : "").lemma;
      }
      if (!lemmas[start]->empty() && Dictionary::normalize(*lemmas[start]) !=
                                        Dictionary::normalize(first)) {
        std::string canonical = *lemmas[start];
        for (size_t k = start + 1; k < start + length; ++k)
          canonical += " " + words[k];
        canonical = Dictionary::strip_punct(canonical);
        match = dictionary.lookup(canonical);
        if (match || lexicon.lookup_expression(canonical))
          return ExpressionMatch{std::move(match), candidate, start, length,
                                 canonical};
      }
    }
  return std::nullopt;
}

class SentenceTranslations {
public:
  template <class Produce, class Cancelled>
  std::string get(const std::string& context, bool refresh, Produce produce,
                  Cancelled cancelled) {
    std::lock_guard lock(mutex_);
    if (cancelled())
      throw RequestCancelled();
    auto found = sentences_.find(context);
    if (!refresh && found != sentences_.end())
      return found->second;
    // Selection cancellation does not discard a translation already in flight.
    std::string sentence = produce();
    if (sentence.empty())
      throw std::runtime_error("Empty translation");
    sentences_[context] = sentence;
    return sentence;
  }

private:
  std::mutex mutex_;
  std::unordered_map<std::string, std::string> sentences_;
};

const int kMaxSenses = 3;

// First occurrence of `w` in `s` as a whole word, -1 if none: a plain indexOf
// finds "ice" in "juice"
int find_word(const QString& s, const QString& w,
              Qt::CaseSensitivity cs = Qt::CaseSensitive) {
  if (w.isEmpty())
    return -1;
  auto is_word = [](QChar c) { return c.isLetterOrNumber() || c == '\''; };
  for (int at = s.indexOf(w, 0, cs); at >= 0; at = s.indexOf(w, at + 1, cs))
    if ((at == 0 || !is_word(s[at - 1])) &&
        (at + w.size() == s.size() || !is_word(s[at + w.size()])))
      return at;
  return -1;
}

// CEFR badge: green for basic words, blue, then purple for advanced ones
QString level_color(const std::string& level) {
  if (level.starts_with("A"))
    return "#3f9d5a";
  if (level.starts_with("B"))
    return "#3b78c4";
  return "#9333ea";
}

QLabel* make_chip(const QString& text, QWidget* parent,
                  const char* name = "chip") {
  auto* chip = new QLabel(text, parent);
  chip->setObjectName(name);
  // one height for all chips, the level one has no border: the popup's spare
  // height must not stretch them either
  chip->setFixedHeight(16);
  chip->setAlignment(Qt::AlignCenter);
  chip->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
  return chip;
}

// Speaker with two sound waves, in outline, as tall as a capital letter of
// `font` and standing on its baseline: `pad` around it, the font's descent
// under it. The button is aligned with the bottom of the word's label.
QPixmap speaker_pixmap(const QString& color, const QFont& font, int pad,
                       qreal dpr) {
  // cropped to the drawing, strokes included
  const QString svg =
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='3 4.6 18.6 14.8' "
      "fill='none' stroke='" + color + "' stroke-width='1.8' "
      "stroke-linecap='round' stroke-linejoin='round'>"
      "<path d='M4 9.5h3l4.5-4v13l-4.5-4H4z'/>"
      "<path d='M15.5 9.5a3.5 3.5 0 0 1 0 5'/>"
      "<path d='M18.5 7a7 7 0 0 1 0 10'/></svg>";
  const QFontMetricsF fm(font);
  const qreal h = fm.capHeight(), w = h * 18.6 / 14.8;
  const QSizeF size(w + 2 * pad, h + pad + fm.descent());
  QPixmap pixmap((size * dpr).toSize());
  pixmap.setDevicePixelRatio(dpr);
  pixmap.fill(Qt::transparent);
  QPainter painter(&pixmap);
  painter.setRenderHint(QPainter::Antialiasing);
  QSvgRenderer(svg.toUtf8()).render(&painter, QRectF(pad, pad, w, h));
  return pixmap;
}

QIcon speaker_icon(const QFont& font, int pad, qreal dpr) {
  QIcon icon;
  icon.addPixmap(speaker_pixmap("#a0a0a8", font, pad, dpr), QIcon::Normal);
  icon.addPixmap(speaker_pixmap("#4a4a54", font, pad, dpr), QIcon::Disabled);
  return icon;
}

QString html(const std::string& s) {
  return QString::fromStdString(s).toHtmlEscaped();
}

// Section title with a line to the right: "Dictionary ———————"
QWidget* make_caption(const QString& text, QWidget* parent) {
  auto* row = new QWidget(parent);
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(0, 0, 0, 0);

  auto* label = new QLabel(text, row);
  label->setObjectName("caption");
  auto* line = new QFrame(row);
  line->setObjectName("captionLine");
  line->setFixedHeight(1);

  layout->addWidget(label);
  layout->addWidget(line, 1);
  return row;
}

constexpr const char* kImproveTip =
    "Left click: recognize the area again\nRight click: another sentence";

// Translation card shown next to the clicked word
class Popup : public QFrame {
public:
  std::function<void()> on_add_to_anki;
  std::function<void()> on_retranslate;
  std::function<void()> on_improve_ocr;
  std::function<void()> on_rebuild_context;
  std::function<void()> on_pronounce;
  // a new word is shown
  std::function<void()> on_shown;

  explicit Popup(QWidget* parent) : QFrame(parent) {
    setObjectName("popup");
    setStyleSheet(kPopupStyle);
    setFixedWidth(460);
    parent->installEventFilter(this);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 10, 14, 12);
    layout->setSpacing(6);

    layout->addWidget(make_caption("Dictionary", this));

    auto* head = new QHBoxLayout();
    head->setSpacing(8);
    word_ = new QLabel(this);
    word_->setObjectName("word");
    // both on the bottom: the icon stands on the word's baseline
    head->addWidget(word_, 0, Qt::AlignBottom);
    speak_ = new QPushButton(this);
    speak_->setObjectName("speak");
    word_->ensurePolished(); // the font size of #word
    const QIcon speaker = speaker_icon(word_->font(), 3, devicePixelRatioF());
    const QSize speaker_size =
        speaker_pixmap("#000", word_->font(), 3, devicePixelRatioF())
            .deviceIndependentSize()
            .toSize();
    speak_->setIcon(speaker);
    speak_->setIconSize(speaker_size);
    speak_->setFixedSize(speaker_size);
    speak_->setCursor(Qt::PointingHandCursor);
    connect(speak_, &QPushButton::clicked, this, [this] {
      if (on_pronounce)
        on_pronounce();
    });
    head->addWidget(speak_, 0, Qt::AlignBottom);
    head->addStretch();
    anki_ = new QPushButton(this);
    anki_->setObjectName("anki");
    anki_->setCursor(Qt::PointingHandCursor);
    connect(anki_, &QPushButton::clicked, this, [this] {
      if (on_add_to_anki)
        on_add_to_anki();
    });
    head->addWidget(anki_);
    layout->addLayout(head);

    // level, transcription, part of speech, form, style
    auto* chips_row = new QWidget(this);
    chips_row->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    chips_ = new QHBoxLayout(chips_row);
    chips_->setContentsMargins(0, 0, 0, 0);
    chips_->setSpacing(4);
    layout->addWidget(chips_row);

    // the meaning in simple English: the main thing of the card
    definition_ = new QLabel(this);
    definition_->setObjectName("definition");
    definition_->setWordWrap(true);
    definition_->setTextFormat(Qt::RichText);
    layout->addWidget(definition_);

    synonyms_ = new QLabel(this);
    synonyms_->setObjectName("synonyms");
    synonyms_->setWordWrap(true);
    synonyms_->setTextFormat(Qt::RichText);
    layout->addWidget(synonyms_);

    // the parts of the word, a card each
    components_ = new QWidget(this);
    auto* components_layout = new QVBoxLayout(components_);
    components_layout->setContentsMargins(0, 4, 0, 0);
    components_layout->setSpacing(4);
    auto* components_caption = new QLabel("Components", components_);
    components_caption->setObjectName("caption");
    components_layout->addWidget(components_caption);
    layout->addWidget(components_);

    // the Russian translations: a section of their own, they ran into the
    // definition above
    layout->addSpacing(4);
    layout->addWidget(make_caption("Translations", this));
    senses_ = new QLabel(this);
    senses_->setWordWrap(true);
    senses_->setTextFormat(Qt::RichText);
    layout->addWidget(senses_);

    layout->addSpacing(4);
    layout->addWidget(make_caption("Context", this));

    // the recognized sentence with a button to recognize the area again (left
    // click) or take another sentence around the word (right click), right
    // above the one to translate the sentence again
    auto* context_row = new QHBoxLayout();
    context_row->setSpacing(8);
    context_ = new QLabel(this);
    context_->setWordWrap(true);
    context_->setTextFormat(Qt::RichText);
    context_row->addWidget(context_, 1, Qt::AlignTop);
    improve_ = new QPushButton(this);
    improve_->setObjectName("anki");
    improve_->setCursor(Qt::PointingHandCursor);
    connect(improve_, &QPushButton::clicked, this, [this] {
      if (on_improve_ocr)
        on_improve_ocr();
    });
    improve_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(improve_, &QPushButton::customContextMenuRequested, this,
            [this](const QPoint&) {
              if (on_rebuild_context && improve_->isEnabled())
                on_rebuild_context();
            });
    context_row->addWidget(improve_, 0, Qt::AlignTop);
    layout->addLayout(context_row);

    // the sentence translation with a button to translate it again
    auto* translation_row = new QHBoxLayout();
    translation_row->setSpacing(8);
    translation_ = new QLabel(this);
    translation_->setObjectName("translation");
    translation_->setWordWrap(true);
    translation_row->addWidget(translation_, 1);
    retranslate_ = new QPushButton("↻", this);
    retranslate_->setObjectName("anki");
    retranslate_->setCursor(Qt::PointingHandCursor);
    retranslate_->setToolTip("Translate the sentence again");
    connect(retranslate_, &QPushButton::clicked, this, [this] {
      if (on_retranslate)
        on_retranslate();
    });
    translation_row->addWidget(retranslate_, 0, Qt::AlignTop);
    layout->addLayout(translation_row);

    hide();
  }

  // `defining`: the definition is asked from the model, set_explanation()
  // gets the answer
  void show_word(const QRect& anchor, const std::string& word,
                 const std::string& context,
                 const std::optional<DictEntry>& entry, const WordInfo& info,
                 bool defining, const QString& dict_error,
                 const std::string& marked = "") {
    anchor_ = anchor;
    const std::string clean = Dictionary::strip_punct(word);
    ++shown_;
    word_text_ = clean;
    phrase_ = QString::fromStdString(marked.empty() ? clean : marked);
    context_text_ = QString::fromStdString(context).simplified().toStdString();
    entry_ = entry;
    info_ = info;
    defining_ = defining;
    translating_ = true;
    options_ = dict_options(entry);
    word_ru_.clear();
    sentence_ru_.clear();
    sentence_only_ = false;
    set_improve_state("OCR", true, kImproveTip);
    // the card is added with the translation in context, so wait for it
    set_anki_state(shown_, "Translating…", false);
    retranslate_->setEnabled(false);

    word_->setText(QString::fromStdString(
        !info.lemma.empty() ? info.lemma : entry ? entry->headword : clean));
    audio_path_.clear();

    const auto senses = pick_senses(entry);
    if (info_.pos.empty() && !senses.empty())
      info_.pos = senses.front().pos;
    show_chips();
    show_definition();

    synonyms_->setVisible(!info.synonyms.empty());
    QStringList synonyms;
    for (const auto& w : info.synonyms)
      synonyms << QString::fromStdString(w).toHtmlEscaped();
    synonyms_->setText("Synonyms: <i>" + synonyms.join(", ") + "</i>");
    show_components();

    if (!dict_error.isEmpty())
      senses_->setText("<span style='color:#d08770'>" +
                       dict_error.toHtmlEscaped() + "</span>");
    else if (senses.empty())
      senses_->setText(
          "<span style='color:#8a8a93'>Not found in the dictionary</span>");
    else
      senses_->setText(senses_html(senses, info_.pos));

    context_->setText(highlight(context, marked.empty() ? clean : marked));
    translated_.clear();
    sentence_.clear();
    highlighted_ = false;
    translation_->setText("…");

    fit(true);
    show();
    raise();
    if (on_shown)
      on_shown();
  }

  // The local model streams the sentence translation as text with the word in
  // **…** (see marked_md)
  void append_translation(const std::string& piece) {
    translated_ += QString::fromStdString(piece);
    show_marked(bold_md_to_html(translated_, false), false);
  }

  void show_marked_final() {
    show_marked(bold_md_to_html(translated_, true), true);
  }

  void show_fixed_translation(const QString& sentence) {
    show_result(sentence, {}, {}, true);
  }

  // Translation of the word alone, for when the sentence translation does
  // not show which words are its: ignored if a dictionary translation was
  // found there
  void set_word_translation(const QString& word) {
    if (!word_ru_.empty() || word.isEmpty())
      return;
    show_result(sentence_shown_, find_any(sentence_shown_, {word}), word, true);
  }

  // Another translation of the sentence ("↻"): the word is already known,
  // only marked in the new sentence
  void append_sentence(const std::string& piece) {
    sentence_ += QString::fromStdString(piece);
    auto [sentence, span] = parse_marked(bold_md_to_html(sentence_, false), false);
    span = checked(sentence, span);
    if (!span.len)
      span = find_any(sentence, options_);
    if (!span.len)
      span = find_any(sentence, {fixed_word_});
    show_result(sentence, span, fixed_word_, true);
  }

  // a new translation of the same word is coming
  // Another translation of the sentence is coming; the word in context stays
  void restart_sentence() {
    sentence_only_ = true;
    fixed_word_ = QString::fromStdString(word_ru_);
    sentence_.clear();
    highlighted_ = false;
    translation_->setText("…");
    translating_ = true;
    update_anki_state();
    retranslate_->setEnabled(false);
  }

  // a translation of the word is found in the sentence
  bool word_found() const { return !word_ru_.empty(); }
  // ...and highlighted there
  bool highlighted() const { return highlighted_; }
  // the translation in the card, without markup
  std::string sentence() const { return sentence_shown_.toStdString(); }
  // ...with the highlighted words in **…**, as the model answered: "↻" shows
  // it the previous answers, and without the marks it stops marking too
  std::string marked_sentence() const {
    if (!highlighted_)
      return sentence();
    return (sentence_shown_.left(highlight_.at) + "**" +
            sentence_shown_.mid(highlight_.at, highlight_.len) + "**" +
            sentence_shown_.mid(highlight_.at + highlight_.len))
        .toStdString();
  }

  // Alignment may select only text already present in the fixed translation.
  void set_aligned(QString words) {
    words = words.section('\n', 0, 0).remove("**").remove('"').trimmed();
    const int at = find_word(sentence_shown_, words, Qt::CaseInsensitive);
    if (at < 0)
      return;
    const Span span{at, int(words.size())};
    show_result(sentence_shown_, span,
                sentence_shown_.mid(span.at, span.len).toLower(), true);
  }

  void finish_translation() {
    retranslate_->setEnabled(true);
    translating_ = false;
    update_anki_state();
  }

  // the model's definition and style (Lexicon::apply_model_answer); empty if
  // it failed: the dictionary definitions stay
  void set_explanation(const std::string& answer) {
    Lexicon::apply_model_answer(info_, answer);
    defining_ = false;
    show_chips();
    show_definition();
    update_anki_state();
    fit();
  }

  // the definition is still being asked
  bool defining() const { return defining_; }
  const WordInfo& info() const { return info_; }

  // `shown` is what shown() returned when the request started: a newer word
  // ignores stale results
  void set_anki_state(int shown, const QString& text, bool enabled,
                      const QString& tooltip = "") {
    if (shown != shown_)
      return;
    anki_->setText(text);
    anki_->setEnabled(enabled);
    anki_->setToolTip(tooltip);
  }

  void set_improve_state(const QString& text, bool enabled,
                         const QString& tooltip) {
    improve_->setText(text);
    improve_->setEnabled(enabled);
    improve_->setToolTip(tooltip);
  }

  // for the card shown `shown`-th: a later card keeps its own state
  void set_pronounce_state(int shown, bool enabled, const QString& tooltip) {
    if (shown != shown_)
      return;
    speak_->setEnabled(enabled);
    speak_->setToolTip(tooltip);
  }

  // the dictionary has no Russian translation of the word
  bool needs_translations() const {
    if (!entry_)
      return true;
    for (const auto& s : entry_->senses)
      if (!s.translations.empty())
        return false;
    return true;
  }

  // the model is asked for the translations (needs_translations)
  void set_translations_pending() {
    senses_->setText("<span style='color:#8a8a93'>Not found in the "
                     "dictionary, asking the model…</span>");
  }

  // The model's translations of the word shown `shown`-th, empty if it
  // failed. They go to the Anki card as the dictionary's would.
  void set_model_translations(int shown, const std::vector<Sense>& senses) {
    if (shown != shown_)
      return;
    if (senses.empty()) {
      senses_->setText(
          "<span style='color:#8a8a93'>Not found in the dictionary</span>");
      return;
    }
    if (!entry_)
      entry_ = DictEntry{word_text_, "", {}};
    entry_->senses.insert(entry_->senses.begin(), senses.begin(), senses.end());
    options_ = dict_options(entry_);
    senses_->setText(senses_html(pick_senses(entry_), info_.pos) +
                     "<div style='color:#8a8a93; font-size:12px'>by the "
                     "model</div>");
    fit();
  }

  // the recording of the word shown `shown`-th is downloaded
  void set_audio(int shown, const std::string& path) {
    if (shown != shown_)
      return;
    audio_path_ = path;
    set_pronounce_state(shown, !path.empty(),
                        path.empty() ? "No pronunciation" : "Pronunciation");
  }
  // empty until downloaded
  const std::string& audio_path() const { return audio_path_; }

  int shown() const { return shown_; }
  AnkiNote note() const {
    return make_anki_note(word_text_, entry_, info_, context_text_, word_ru_,
                          sentence_ru_);
  }
  std::string headword() const {
    return !info_.lemma.empty() ? info_.lemma
           : entry_             ? entry_->headword
                                : word_text_;
  }

  void set_translation_error(const QString& error) {
    finish_translation();
    translation_->setText("<span style='color:#d08770'>" +
                          error.toHtmlEscaped() + "</span>");
    fit();
  }

protected:
  // clicks inside the card must not reach the overlay, which hides the card
  void mousePressEvent(QMouseEvent* e) override { e->accept(); }

private:
  // the card is added once both the translation and the definition are there
  void update_anki_state() {
    set_anki_state(shown_,
                   translating_ ? "Translating…"
                   : defining_  ? "Defining…"
                                : "+ Anki",
                   !translating_ && !defining_);
  }

  void show_chips() {
    while (QLayoutItem* item = chips_->takeAt(0)) {
      delete item->widget();
      delete item;
    }
    QWidget* row = chips_->parentWidget();
    if (!info_.level.empty()) {
      auto* level = make_chip(QString::fromStdString(info_.level), row, "level");
      level->setStyleSheet("background-color:" + level_color(info_.level));
      level->setToolTip(info_.level_estimated
                            ? "CEFR level, estimated from the word's frequency"
                            : "CEFR level");
      chips_->addWidget(level, 0, Qt::AlignVCenter);
    }
    if (entry_ && !entry_->ipa.empty()) {
      auto* ipa = new QLabel(QString::fromStdString(entry_->ipa), row);
      ipa->setObjectName("ipa");
      ipa->setFixedHeight(16);
      ipa->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
      chips_->addWidget(ipa, 0, Qt::AlignVCenter);
    }
    auto chip = [&](const std::string& text, const QString& tooltip) {
      if (text.empty())
        return;
      QString t = QString::fromStdString(text);
      t[0] = t[0].toUpper();
      auto* c = make_chip(t, row);
      c->setToolTip(tooltip);
      chips_->addWidget(c, 0, Qt::AlignVCenter);
    };
    chip(info_.pos, "Part of speech");
    chip(info_.inflection, "Form of " + QString::fromStdString(info_.lemma));
    for (const auto& l : info_.labels)
      chip(l, "Style");
    chips_->addStretch();
  }

  void show_definition() {
    QString text;
    if (!info_.definition.empty())
      text = QString::fromStdString(info_.definition).toHtmlEscaped();
    else if (defining_)
      text = "<span style='color:#8a8a93'>Defining…</span>";
    else if (!info_.glosses.empty())
      text = QString::fromStdString(info_.glosses.front()).toHtmlEscaped();
    if (!text.isEmpty() && !info_.example.empty())
      text += "<div style='margin-top:8px; color:#b4b4be; font-size:14px'>" +
              QString::fromStdString(info_.example).toHtmlEscaped() +
              "</div>";
    definition_->setVisible(!text.isEmpty());
    definition_->setText(text);
  }

  void show_components() {
    auto* layout = static_cast<QVBoxLayout*>(components_->layout());
    // the caption stays
    while (layout->count() > 1) {
      QLayoutItem* item = layout->takeAt(1);
      delete item->widget();
      delete item;
    }
    // one label per part, the part and its meaning in a table: a wrapped
    // label in a row layout got less height than it needs from fit() and was
    // cut off
    for (const auto& c : info_.components) {
      auto* card = new QLabel(components_);
      card->setObjectName("component");
      card->setWordWrap(true);
      card->setText(
          "<table cellspacing=0 cellpadding=0><tr>"
          "<td valign=middle style='padding-right:10px; color:#cfe3ff; "
          "font-size:19px'>" +
          html(c.part) +
          "</td><td valign=middle style='color:#c8c8d0; font-size:14px'>" +
          html(c.meaning) + "</td></tr></table>");
      layout->addWidget(card);
    }
    components_->setVisible(!info_.components.empty());
  }

  // senses that have Russian translations first; only the first few are shown
  static std::vector<Sense> pick_senses(const std::optional<DictEntry>& entry) {
    std::vector<Sense> out;
    if (!entry)
      return out;
    for (const auto& s : entry->senses)
      if (!s.translations.empty() && out.size() < kMaxSenses)
        out.push_back(s);
    for (const auto& s : entry->senses)
      if (s.translations.empty() && out.size() < kMaxSenses)
        out.push_back(s);
    return out;
  }

  // `info_pos` is shown in the chips already
  static QString senses_html(const std::vector<Sense>& senses,
                             const std::string& info_pos) {
    QString out;
    for (size_t i = 0; i < senses.size(); ++i) {
      const auto& s = senses[i];
      QStringList ru;
      for (const auto& t : s.translations)
        ru << QString::fromStdString(t);

      // the English definition only where there is no translation
      QString def = ru.isEmpty() ? QString::fromStdString(s.definition) : "";
      if (def.size() > 140)
        def = def.left(137) + "…";

      out += "<div style='margin-bottom:6px'>";
      if (!ru.isEmpty())
        out += "<span style='color:#c8c8d0; font-size:15px'>" +
               ru.join(", ").toHtmlEscaped() + "</span>";
      if (s.pos != (i > 0 ? senses[i - 1].pos : info_pos) && !s.pos.empty())
        out += " <span style='color:#8a8a93; font-size:13px'>" + html(s.pos) +
               "</span>";
      if (!def.isEmpty())
        out += (ru.isEmpty() ? "" : "<br>") +
               QString("<span style='color:#b8b8c0'>") + def.toHtmlEscaped() +
               "</span>";
      out += "</div>";
    }
    return out;
  }

  // context with the clicked word highlighted like on screen
  static QString highlight(const std::string& context,
                           const std::string& word) {
    QString text = QString::fromStdString(context).simplified();
    QString w = QString::fromStdString(word);
    int at = find_word(text, w);
    if (at < 0)
      return text.toHtmlEscaped();
    return text.left(at).toHtmlEscaped() +
           "<span style='color:#e5c100; font-weight:600'>" +
           w.toHtmlEscaped() + "</span>" +
           text.mid(at + w.size()).toHtmlEscaped();
  }

  struct Span {
    int at = 0, len = 0;
  };

public:
  // Translation of the sentence with the clicked word in <b>: the tag is
  // carried over to the word's translation by Yandex, and by the local model
  // as **…** (bold_md_to_html). Without it the word is found by its
  // dictionary translations.
  void show_marked(const QString& html, bool done = true) {
    auto [sentence, span] = parse_marked(html, done);
    span = checked(sentence, span);
    const QString marked = sentence.mid(span.at, span.len);

    // the dictionary form if the marked word is one of the dictionary words;
    // not for a phrase: "работа переводчика" stays whole
    static const QRegularExpression space("\\s+");
    QString word = marked;
    for (const auto& option : options_)
      if (word.split(space).size() == option.split(space).size() &&
          find_phrase(word, option, true).len) {
        word = option;
        break;
      }
    if (!span.len) {
      word.clear();
      span = find_any(sentence, options_, &word);
      // "цветок" found as "цветущих": the word as it is in the sentence,
      // not a dictionary word of another part of speech
      const QString hit = sentence.mid(span.at, span.len);
      if (span.len && !find_phrase(hit, word, true).len)
        word = hit;
    }
    show_result(sentence, span, word, done);
  }

  // The local model marks the word with **…** (markdown) much more often than
  // with <b>: text -> escaped HTML with <b>. While streaming, a lone "*" at the
  // end may be the first half of "**" and is not shown.
  static QString bold_md_to_html(const QString& text, bool done) {
    QString t = text;
    if (!done && t.endsWith('*') && !t.endsWith("**"))
      t.chop(1);
    const QStringList parts = t.toHtmlEscaped().split("**");
    QString out = parts.front();
    for (int i = 1; i < parts.size(); ++i)
      out += (i % 2 ? "<b>" : "</b>") + parts[i];
    return out;
  }

private:
  // Sentence without tags and the text of its first <b>.
  // `done`: no more text is coming; while streaming, an unclosed <b> marks
  // up to the end, and a tag still being written is not shown.
  static std::pair<QString, Span> parse_marked(QString html, bool done) {
    if (!done)
      if (const int lt = html.lastIndexOf('<'); lt > html.lastIndexOf('>'))
        html.truncate(lt);
    static const QRegularExpression tag("<(/?)([a-zA-Z]*)[^>]*>");
    QString sentence;
    Span span;
    bool open = false; // inside the first <b>
    int from = 0;
    auto text = [](QString t) {
      return t.replace("&lt;", "<")
          .replace("&gt;", ">")
          .replace("&quot;", "\"")
          .replace("&#39;", "'")
          .replace("&nbsp;", " ")
          .replace("&amp;", "&");
    };
    for (auto it = tag.globalMatch(html); it.hasNext();) {
      const auto m = it.next();
      sentence += text(html.mid(from, m.capturedStart() - from));
      from = m.capturedEnd();
      if (m.captured(2).toLower() != "b")
        continue;
      if (m.captured(1).isEmpty() && !span.len && !open) {
        span.at = sentence.size();
        open = true;
      } else if (!m.captured(1).isEmpty() && open) {
        span.len = sentence.size() - span.at;
        open = false;
      }
    }
    sentence += text(html.mid(from));
    if (open) // still streaming the word
      span.len = sentence.size() - span.at;
    // whitespace at the tag edges ("<b> передам </b>") and around the sentence
    span.at = std::min<int>(span.at, sentence.size());
    span.len = std::min<int>(span.len, sentence.size() - span.at);
    while (span.len && sentence[span.at].isSpace()) {
      ++span.at;
      --span.len;
    }
    while (span.len && sentence[span.at + span.len - 1].isSpace())
      --span.len;
    int lead = 0;
    while (lead < sentence.size() && sentence[lead].isSpace())
      ++lead;
    sentence = sentence.mid(lead);
    while (!sentence.isEmpty() && sentence.back().isSpace())
      sentence.chop(1);
    span.at = std::max(0, span.at - lead);
    return {sentence, span};
  }

  // The model may mark an English name it left as is instead of the word:
  // "Смотри **Casa Erotica** по pay-per-view". A mark without Russian letters
  // counts only on the word itself; the word left untranslated is marked
  Span checked(const QString& sentence, Span span) const {
    static const QRegularExpression cyrillic("[\\x{0400}-\\x{04FF}]");
    if (span.len && !sentence.mid(span.at, span.len).contains(cyrillic) &&
        !find_phrase(sentence.mid(span.at, span.len), phrase_).len)
      span = {};
    if (!span.len)
      span = find_phrase(sentence, phrase_);
    return span;
  }

  void show_result(const QString& sentence, Span span, const QString& word,
                   bool done) {
    sentence_shown_ = sentence;
    highlight_ = span;
    highlighted_ = span.len > 0;
    const QString before = sentence.left(span.at),
                  marked = sentence.mid(span.at, span.len),
                  after = sentence.mid(span.at + span.len);
    translation_->setText(
        sentence.isEmpty()
            ? "…"
            : before.toHtmlEscaped() +
                  (span.len ? "<i style='color:#e5c100'>" +
                                  marked.toHtmlEscaped() + "</i>"
                            : "") +
                  after.toHtmlEscaped());
    word_ru_ = word.toStdString();
    // the Anki card shows "[...]" in bold
    sentence_ru_ = (span.len ? before + "[" + marked + "]" + after : sentence)
                       .toStdString();
    fit();
  }

  // Same word in another form: "сообщать" ~ "сообщу", "искусство" ~
  // "искусства". Short words must match exactly
  // `strict`: only the ending differs, "берегу" ~ "берег" but not "цветущих"
  // ~ "цветок" (another part of speech with the same root)
  static bool same_stem(QString a, QString b, bool strict = false) {
    a = a.toLower().replace(QChar(u'ё'), QChar(u'е'));
    b = b.toLower().replace(QChar(u'ё'), QChar(u'е'));
    const int n = std::min(a.size(), b.size());
    if (n < 4)
      return a == b;
    int common = 0;
    while (common < n && a[common] == b[common])
      ++common;
    if (strict)
      return common >= n - 1;
    return common >= 4 && common * 10 >= n * 6;
  }

  // `phrase` ("всё ещё") in `sentence`, word by word
  static Span find_phrase(const QString& sentence, const QString& phrase,
                          bool strict = false) {
    static const QRegularExpression word_re("[\\p{L}-]+");
    QStringList want;
    for (auto it = word_re.globalMatch(phrase); it.hasNext();)
      want << it.next().captured();
    if (want.isEmpty())
      return {};

    std::vector<QRegularExpressionMatch> words;
    for (auto it = word_re.globalMatch(sentence); it.hasNext();)
      words.push_back(it.next());
    for (size_t i = 0; i + want.size() <= words.size(); ++i) {
      int k = 0;
      while (k < want.size() &&
             same_stem(words[i + k].captured(), want[k], strict))
        ++k;
      if (k == want.size()) {
        const auto& last = words[i + k - 1];
        return {int(words[i].capturedStart()),
                int(last.capturedEnd() - words[i].capturedStart())};
      }
    }
    return {};
  }

  // The first of `phrases` found in `sentence`, then, if none is there whole,
  // a long word of one: "нотариально заверенный" -> "с нотариальным
  // удостоверением". `found` gets the phrase.
  static Span find_any(const QString& sentence, const QStringList& phrases,
                       QString* found = nullptr) {
    for (const auto& phrase : phrases)
      if (Span span = find_phrase(sentence, phrase); span.len) {
        if (found)
          *found = phrase;
        return span;
      }
    static const QRegularExpression word_re("\\p{L}{5,}");
    for (const auto& phrase : phrases) {
      QStringList long_words;
      for (auto it = word_re.globalMatch(phrase); it.hasNext();)
        long_words << it.next().captured();
      if (long_words.size() < 2)
        continue; // a single word was tried whole
      std::sort(long_words.begin(), long_words.end(),
                [](const QString& a, const QString& b) {
                  return a.size() > b.size();
                });
      for (const auto& w : long_words)
        if (Span span = find_phrase(sentence, w); span.len) {
          if (found)
            *found = phrase;
          return span;
        }
    }
    return {};
  }

  // "банк", "берег", "всё ещё" without stress marks
  static QStringList dict_options(const std::optional<DictEntry>& entry) {
    QStringList out;
    if (entry)
      for (const auto& s : entry->senses)
        for (const auto& t : s.translations)
          for (auto part : QString::fromStdString(t)
                               .remove(QChar(0x0301))
                               .split(QRegularExpression("[,;]"))) {
            part = part.trimmed();
            if (!part.isEmpty() && !out.contains(part))
              out << part;
          }
    return out;
  }

  // As tall as the text at the card's width: adjustSize() takes the height
  // the wrapped labels want at a narrower width, and the spare height went
  // between the lines. While the word is processed the card only grows, and
  // stays on its side of the word: it does not jump with each streamed piece.
  // `fresh`: a new word, the size and the side are chosen anew.
  void fit(bool fresh = false) {
    // a label's new text invalidates only the top layout: the rows of labels
    // (the translation and its button) kept the old heights, and the card was
    // too short for the new text, which was cut off
    for (auto* l : findChildren<QLayout*>())
      l->invalidate();
    layout()->invalidate();
    int h = heightForWidth(width());
    if (h <= 0)
      h = sizeHint().height();
    if (!fresh)
      h = std::max(h, height());
    resize(width(), h);
    if (fresh)
      above_ = anchor_.bottom() + 6 + h > parentWidget()->height();
    place();
  }

  // the overlay of layer-shell gets the size of the screen from the compositor
  // after show(): the card of the daemon opened right away was placed in a
  // smaller window and covered the word
  bool eventFilter(QObject* o, QEvent* e) override {
    if (o == parentWidget() && e->type() == QEvent::Resize && isVisible())
      place();
    return QFrame::eventFilter(o, e);
  }

  // the layout grows the card past fit() too: its minimum size follows the
  // labels' new text
  void resizeEvent(QResizeEvent* e) override {
    QFrame::resizeEvent(e);
    if (isVisible())
      place();
  }

  // under the word, or above it if there was no room below (fit). The card
  // grown past its side's room goes to the other side if it fits there:
  // clamped to the screen it covered the word
  void place() {
    QWidget* p = parentWidget();
    const int below = p->height() - anchor_.bottom() - 6,
              above = anchor_.top() - 6;
    if (height() > (above_ ? above : below) &&
        height() <= (above_ ? below : above))
      above_ = !above_;
    // TODO: remove, debugging the card covering the word in the daemon
    std::cerr << "place: parent " << p->width() << "x" << p->height()
              << " anchor " << anchor_.top() << "-" << anchor_.bottom()
              << " card " << height() << " above " << above_ << "\n";
    int x = std::clamp(anchor_.left(), 0, std::max(0, p->width() - width()));
    int y = above_ ? anchor_.top() - height() - 6 : anchor_.bottom() + 6;
    move(x, std::clamp(y, 0, std::max(0, p->height() - height())));
  }

  bool above_ = false;

  QRect anchor_;
  QString translated_, sentence_;
  QString sentence_shown_; // the translation in the card, without markup
  Span highlight_;         // the word's translation in it
  bool highlighted_ = false;
  // dictionary translations, to find the word in the sentence translation
  QStringList options_;
  QLabel *word_, *definition_, *synonyms_, *senses_, *context_,
      *translation_;
  QHBoxLayout* chips_;
  QWidget* components_;
  QPushButton *anki_, *retranslate_, *improve_, *speak_;
  // "↻": only the sentence is translated again, the word in context stays
  bool sentence_only_ = false;
  QString fixed_word_;

  // what the card is made from
  int shown_ = 0;
  QString phrase_; // the clicked word or phrase, English
  std::string word_text_, context_text_, word_ru_, sentence_ru_, audio_path_;
  std::optional<DictEntry> entry_;
  WordInfo info_;
  // the card waits for both
  bool translating_ = false, defining_ = false;
};

// Fullscreen transparent overlay: Esc closes it, click on empty space
// hides the popup, R rebuilds the sentence of the selected word, Shift held
// shows the card of the word under the cursor
class Overlay : public QWidget {
public:
  std::function<void()> on_close;
  std::function<void()> on_background_click;
  std::function<void()> on_rebuild_context;
  std::function<void(bool pressed)> on_shift;

protected:
  void keyPressEvent(QKeyEvent* e) override {
    if (e->key() == Qt::Key_Escape && on_close)
      on_close();
    else if (e->key() == Qt::Key_R && on_rebuild_context)
      on_rebuild_context();
    else if (e->key() == Qt::Key_Shift && !e->isAutoRepeat() && on_shift)
      on_shift(true);
  }
  void keyReleaseEvent(QKeyEvent* e) override {
    if (e->key() == Qt::Key_Shift && !e->isAutoRepeat() && on_shift)
      on_shift(false);
  }
  void mousePressEvent(QMouseEvent*) override {
    if (on_background_click)
      on_background_click();
  }
};

// Cursor entering and leaving the word buttons it is installed on
class HoverFilter : public QObject {
public:
  std::function<void(QPushButton*, bool entered)> on_hover;
  using QObject::QObject;

protected:
  bool eventFilter(QObject* o, QEvent* e) override {
    if ((e->type() == QEvent::Enter || e->type() == QEvent::Leave) && on_hover)
      on_hover(static_cast<QPushButton*>(o), e->type() == QEvent::Enter);
    return false;
  }
};

void make_layer_overlay(QWidget& window) {
  window.winId(); // create the QWindow before configuring layer-shell
  auto* layer = LayerShellQt::Window::get(window.windowHandle());
  layer->setLayer(LayerShellQt::Window::LayerOverlay);
  layer->setAnchors(LayerShellQt::Window::Anchors(
      LayerShellQt::Window::AnchorTop | LayerShellQt::Window::AnchorBottom |
      LayerShellQt::Window::AnchorLeft | LayerShellQt::Window::AnchorRight));
  layer->setExclusiveZone(-1);
  layer->setKeyboardInteractivity(
      LayerShellQt::Window::KeyboardInteractivityExclusive);
  layer->setScope("enghelper");
}

// filled by tools/fetch_dictionaries.py
std::string data_dir() {
  const char* xdg = std::getenv("XDG_DATA_HOME");
  std::string base =
      xdg && *xdg ? xdg : std::string(std::getenv("HOME")) + "/.local/share";
  return base + "/EngHelper";
}

// Sentence as HTML with the word in <b>: Yandex carries the tag over to the
// word's translation. Case-insensitive: the sentence may be re-cased.
std::string marked_html(const std::string& sentence, const std::string& word) {
  const QString s = QString::fromStdString(sentence),
                w = QString::fromStdString(word);
  const int at = find_word(s, w, Qt::CaseInsensitive);
  if (at < 0)
    return s.toHtmlEscaped().toStdString();
  return (s.left(at).toHtmlEscaped() + "<b>" +
          s.mid(at, w.size()).toHtmlEscaped() + "</b>" +
          s.mid(at + w.size()).toHtmlEscaped())
      .toStdString();
}

// Sentence with the word in **…** for the local model: unlike <b>, which it
// keeps rarely and which spoils the translation ("make <b>sacrifices</b> to it"
// -> "будем готовы к этому"), it carries the markdown over to the word's
// translation, so one request gives both the sentence and the word
std::string marked_md(const std::string& sentence, const std::string& word) {
  const QString s = QString::fromStdString(sentence),
                w = QString::fromStdString(word);
  const int at = find_word(s, w, Qt::CaseInsensitive);
  if (at < 0)
    return sentence;
  return (s.left(at) + "**" + s.mid(at, w.size()) + "**" + s.mid(at + w.size()))
      .toStdString();
}

// The sentence of the i-th word as indices of `words` in reading order: the
// run of `order` around it that makes up its context. Neighbours may have
// another context (build_contexts goes by the line height of each word), so
// it is not where the contexts are equal.
std::vector<size_t> sentence_of(const std::vector<Word>& words,
                                const std::vector<size_t>& order, size_t i) {
  const size_t at = std::find(order.begin(), order.end(), i) - order.begin();
  if (at == order.size())
    return {i};
  const std::string& context = words[i].context;
  const size_t n = std::count(context.begin(), context.end(), ' ') + 1;
  for (size_t b = at + 1 >= n ? at + 1 - n : 0; b <= at; ++b) {
    if (b + n > order.size())
      break;
    std::string text;
    for (size_t k = b; k < b + n; ++k)
      text += (k > b ? " " : "") + words[order[k]].text;
    if (text == context)
      return {order.begin() + b, order.begin() + b + n};
  }
  return {i};
}

std::string join_words(const std::vector<Word>& words,
                       const std::vector<size_t>& seq, size_t b, size_t e) {
  std::string out;
  for (size_t k = b; k < e; ++k)
    out += (k > b ? " " : "") + words[seq[k]].text;
  return out;
}

// Up to `n` words after the `at`-th one of the sentence `seq`, for phrasal
// verbs: "FELL" -> {"FOR", "HER"}. Punctuation ends the run: "CONTRARY! IS"
// -> {}
std::vector<std::string> next_words(const std::vector<Word>& words,
                                    const std::vector<size_t>& seq, size_t at,
                                    size_t n = 2) {
  std::vector<std::string> out;
  auto ends_clean = [](const std::string& t) {
    return !t.empty() && Dictionary::strip_punct(t).size() == t.size();
  };
  for (size_t k = at + 1; k < seq.size() && out.size() < n; ++k) {
    if (!ends_clean(words[seq[k - 1]].text))
      break;
    out.push_back(Dictionary::strip_punct(words[seq[k]].text));
  }
  return out;
}

// Words between a verb and its particle: "sort *it* out", "laugh *the whole
// thing* off". A pronoun alone, or a noun phrase after a determiner, without
// prepositions and conjunctions: "look *at the book* on" is not "look on"
bool object_gap(const std::vector<std::string>& gap) {
  static const std::set<std::string> pronouns = {
      "it",        "them",     "him",      "her",     "me",
      "us",        "you",      "this",     "that",    "these",
      "those",     "something", "someone", "somebody", "everything",
      "everyone",  "anything", "anyone",   "nothing", "one"},
                                      determiners = {
      "the",  "a",    "an",   "my",    "your", "his",     "her",
      "its",  "our",  "their", "this", "that", "these",   "those",
      "some", "any",  "all",  "every", "each", "another", "no"},
                                      stop = {
      "to",  "of",  "at",   "with", "from", "as",     "than", "and",
      "or",  "but", "so",   "if",   "when", "because", "not", "is",
      "are", "was", "were", "be",   "will", "would",  "can", "could"};
  auto lower = [](const std::string& s) {
    return QString::fromStdString(s).toLower().toStdString();
  };
  if (gap.empty())
    return false;
  const std::string first = lower(gap[0]);
  if (gap.size() == 1)
    return pronouns.count(first) > 0;
  // "sort it all out", "sort the problem out"
  if (!determiners.count(first) &&
      !(pronouns.count(first) && gap.size() == 2 &&
        (lower(gap[1]) == "all" || lower(gap[1]) == "both")))
    return false;
  for (size_t k = 1; k < gap.size(); ++k)
    if (stop.count(lower(gap[k])) || Dictionary::is_particle(gap[k]))
      return false;
  return true;
}

std::string entry_headword(const std::optional<DictEntry>& entry) {
  return entry ? entry->headword : "";
}

// Part of the screen around the word, like a screenshot in a mining card: the
// lines of its paragraph and sentence (at most a few above and below), with the
// `marked` words underlined: "sort it out" -> "sort", "out"
std::string picture_base64(const cv::Mat& screen,
                           const std::vector<Word>& words, size_t i,
                           const std::vector<size_t>& marked) {
  const Word& w = words[i];
  const int h = std::max(1, w.line.y2 - w.line.y1);
  const int max_above = 4 * h, max_below = 4 * h;

  int x1 = w.line.x1, y1 = w.line.y1, x2 = w.line.x2, y2 = w.line.y2;
  for (const auto& o : words) {
    // the paragraph, and the sentence if it goes on in another one (subtitle
    // lines)
    if ((o.para_id != w.para_id && o.context != w.context) ||
        o.line.y1 < w.line.y1 - max_above || o.line.y2 > w.line.y2 + max_below)
      continue;
    x1 = std::min(x1, o.line.x1);
    y1 = std::min(y1, o.line.y1);
    x2 = std::max(x2, o.line.x2);
    y2 = std::max(y2, o.line.y2);
  }
  // some of the surroundings too: the chat bubble, the panel
  const int pad_x = 3 * h, pad_y = 2 * h;
  cv::Rect roi = cv::Rect(cv::Point(x1 - pad_x, y1 - pad_y),
                          cv::Point(x2 + pad_x, y2 + pad_y)) &
                 cv::Rect(0, 0, screen.cols, screen.rows);
  if (roi.empty())
    return "";

  cv::Mat pic = screen(roi).clone();
  const int thickness = std::max(2, h / 8);
  // "roll out": each word of the phrase, they may be on different lines
  for (size_t k : marked) {
    const auto& b = words[k].box;
    const int y = b.y2 + thickness - roi.y;
    cv::line(pic, {b.x1 - roi.x, y}, {b.x2 - roi.x, y},
             cv::Scalar(0, 215, 255), thickness);
  }

  constexpr int max_width = 800;
  if (pic.cols > max_width)
    cv::resize(pic, pic, cv::Size(), double(max_width) / pic.cols,
               double(max_width) / pic.cols, cv::INTER_AREA);

  std::vector<uchar> jpg;
  cv::imencode(".jpg", pic, jpg, {cv::IMWRITE_JPEG_QUALITY, 90});
  return QByteArray(reinterpret_cast<const char*>(jpg.data()), jpg.size())
      .toBase64()
      .toStdString();
}

} // namespace

void draw_interface(const cv::Mat& screenshot, Parser& parser,
                    std::vector<Word> recognized, cv::Rect area,
                    std::optional<cv::Point> cursor, bool local_model,
                    std::function<bool()> shift_down) {
  const bool scan = bool(shift_down);
  const char* word_style = scan ? kHiddenWordStyle : kWordStyle;

  static OllamaClient client;
  static YandexTranslator yandex;
  static OpenRouterClient openrouter;
  // the definitions and "↻" from OpenRouter, the local model is not used then;
  // it is after OpenRouter's daily limit (see QuotaExceeded)
  static bool prefer_remote;
  prefer_remote = !local_model && openrouter.configured();
  static const auto remote = [] {
    return prefer_remote && openrouter.available();
  };
  // without OpenRouter the local model gives the definitions (see
  // OllamaClient::explain): loaded now, cold it takes ~30 s instead of ~6.
  // Otherwise OpenRouter also translates if Yandex fails: it is not used.
  if (!remote())
    std::thread([] {
      try {
        client.warmup();
      } catch (...) {
      }
    }).detach();

  // loaded once for all the overlays of the daemon; tried again while missing
  static Dictionary dictionary;
  const std::string dict_path = data_dir() + "/eng-rus/eng-rus";
  const QString dict_error =
      dictionary.loaded() || dictionary.load(dict_path)
          ? QString()
          : QString::fromStdString("Dictionary not found: " + dict_path +
                                   ".ifo");

  // simple definitions, level, style, word parts; missing until
  // tools/fetch_dictionaries.py is run again
  static Lexicon lexicon;
  if (!lexicon.loaded())
    lexicon.load(data_dir());

  Overlay window;
  window.setWindowTitle("EngHelper");
  window.setAttribute(Qt::WA_TranslucentBackground);
  make_layer_overlay(window);

  Popup* popup = new Popup(&window);

  // coordinates from tesseract are in physical pixels, widgets use logical ones
  const double dpr = window.devicePixelRatioF();

  // Words grow when the area is recognized again: new ones are appended, so a
  // button keeps its index; `order` is their reading order
  auto words = std::make_shared<std::vector<Word>>(std::move(recognized));
  auto order = std::make_shared<std::vector<size_t>>(words->size());
  std::iota(order->begin(), order->end(), 0);
  auto buttons = std::make_shared<std::vector<QPushButton*>>();

  // only the answer to the latest click is shown
  auto request_id = std::make_shared<std::atomic<int>>(0);
  auto selected = std::make_shared<QPointer<QPushButton>>();
  auto selected_word = std::make_shared<size_t>(0);
  // the other words of a phrasal verb: "out" of "roll out"
  auto selected_rest = std::make_shared<std::vector<QPointer<QPushButton>>>();
  // the sentence of the selected word as indices of `words`, and the words of
  // it that are marked: "sort", "out" of "sort it out"
  auto selected_seq = std::make_shared<std::vector<size_t>>();
  auto selected_marked = std::make_shared<std::vector<size_t>>();
  auto unselect = [selected, selected_rest, word_style] {
    if (*selected)
      (*selected)->setStyleSheet(word_style);
    for (auto& b : *selected_rest)
      if (b)
        b->setStyleSheet(word_style);
    selected_rest->clear();
  };

  static Pronunciations pronunciations(data_dir() + "/audio");
  static AnkiClient anki;

  // The mp3 is downloaded when the card opens, played from the file and put
  // into the Anki card
  auto* player = new QMediaPlayer(&window);
  player->setAudioOutput(new QAudioOutput(player));
  auto play = [player](const std::string& path) {
    player->stop();
    player->setSource(QUrl::fromLocalFile(QString::fromStdString(path)));
    player->play();
  };
  // `autoplay`: played as soon as it is downloaded, if the card is still there
  auto load_audio = [popup, play](bool autoplay) {
    const int shown = popup->shown();
    popup->set_pronounce_state(shown, false, "Loading…");
    QPointer<Popup> target = popup;
    std::thread([word = popup->headword(), shown, target, play, autoplay] {
      const std::string path = pronunciations.fetch(
          QString::fromStdString(word).toLower().toStdString());
      QMetaObject::invokeMethod(
          qApp,
          [=] {
            if (!target)
              return;
            target->set_audio(shown, path);
            if (!path.empty() && autoplay && target->shown() == shown &&
                target->isVisible())
              play(path);
          },
          Qt::QueuedConnection);
    }).detach();
  };
  popup->on_shown = [load_audio] { load_audio(true); };
  popup->on_pronounce = [popup, play, load_audio] {
    if (!popup->audio_path().empty())
      play(popup->audio_path());
    else
      load_audio(true);
  };

  popup->on_add_to_anki = [popup, selected_word, selected_marked, &screenshot,
                           words] {
    const int shown = popup->shown();
    popup->set_anki_state(shown, "Adding…", false);

    AnkiNote note = popup->note();
    note.picture_base64 =
        picture_base64(screenshot, *words, *selected_word, *selected_marked);

    QPointer<Popup> target = popup;
    note.audio_path = popup->audio_path();
    std::thread([note = std::move(note), word = popup->headword(), shown,
                 target]() mutable {
      QString state = "Added ✓", error;
      bool retry = false;
      try {
        if (note.audio_path.empty())
          note.audio_path = pronunciations.fetch(
              QString::fromStdString(word).toLower().toStdString());
        anki.add(note);
      } catch (const std::exception& e) {
        error = QString::fromStdString(e.what());
        retry = !error.contains("duplicate");
        state = retry ? "Failed: " +
                            (error.size() > 40 ? error.left(39) + "…" : error)
                      : "Already in Anki";
      }
      QMetaObject::invokeMethod(
          qApp,
          [=] {
            if (target)
              target->set_anki_state(shown, state, retry, error);
          },
          Qt::QueuedConnection);
    }).detach();
  };

  window.on_background_click = [&window, popup, request_id, unselect, scan] {
    popup->hide();
    ++*request_id; // cancels the translation in progress
    unselect();
    // the scanner shows nothing else, but takes the clicks of the windows
    // under it
    if (scan && window.on_close)
      window.on_close();
  };

  // Translation of the word shown in the card and its sentence
  struct Request {
    std::string phrase, context;
    // translations of the sentence shown so far, for "↻"
    std::vector<std::string> previous;
    // the word to ask the definition of (see OllamaClient::explain), empty if
    // the dictionaries have one
    std::string define, define_pos;
  };
  auto last = std::make_shared<Request>();
  // Highlights the words of the sentence translation that the model names as
  // the word's, if none is highlighted. Called from the translating thread
  // after the translation is delivered.
  auto align = [](QPointer<Popup> target, int id,
                  std::shared_ptr<std::atomic<int>> request_id, auto deliver,
                  const std::string& sentence_en, const std::string& phrase) {
    std::string sentence_ru;
    QMetaObject::invokeMethod(
        qApp,
        [&] {
          if (target && id == *request_id)
            sentence_ru = target->sentence();
        },
        Qt::BlockingQueuedConnection);
    if (sentence_ru.empty())
      return;
    auto cancelled = [id, request_id] { return id != *request_id; };
    std::string words;
    if (remote())
      try {
        words = openrouter.aligned(sentence_en, sentence_ru, phrase, cancelled);
      } catch (const QuotaExceeded&) {
      }
    if (!remote())
      words = client.aligned(sentence_en, sentence_ru, phrase, cancelled);
    deliver([words = QString::fromStdString(words)](Popup* p) {
      p->set_aligned(words);
    });
  };
  // The definition in simple words from OpenRouter or the local model, after
  // the translation: one model on the CPU answers one request
  // at a time. With Yandex too: it only translates. Called from the
  // translating thread.
  auto explain = [](int id, std::shared_ptr<std::atomic<int>> request_id,
                    auto deliver, const std::string& word,
                    const std::string& pos, const std::string& sentence_en) {
    auto cancelled = [id, request_id] { return id != *request_id; };
    std::string answer;
    try {
      if (remote())
        try {
          answer = openrouter.explain(word, pos, sentence_en, cancelled);
        } catch (const QuotaExceeded& e) {
          std::cerr << e.what() << "\n";
        }
      if (!remote())
        answer = client.explain(word, pos, sentence_en, cancelled);
    } catch (const RequestCancelled&) {
      return;
    } catch (const std::exception& e) {
      std::cerr << "explain: " << e.what() << "\n";
    }
    deliver([answer](Popup* p) { p->set_explanation(answer); });
  };
  auto translations = std::make_shared<SentenceTranslations>();
  auto translate = [popup, request_id, align, explain, translations](Request r,
                                                                   bool refresh = false) {
    const int id = ++*request_id;
    QPointer<Popup> target = popup;
    auto deliver = [id, request_id, target](auto update) {
      QMetaObject::invokeMethod(qApp, [=] {
        if (target && id == *request_id)
          update(target.data());
      }, Qt::QueuedConnection);
    };
    std::thread([r = std::move(r), refresh, id, request_id, deliver, target,
                 align, explain, translations] {
      const std::string sentence_en = OllamaClient::sentence_case(
          QString::fromStdString(r.context).simplified().toStdString());
      auto cancelled = [id, request_id] { return id != *request_id; };
      try {
        const std::string sentence_ru = translations->get(sentence_en, refresh, [&] {
            std::string sentence_ru;
            if (!refresh)
              try {
                const auto html = yandex.translate_html(
                    QString::fromStdString(sentence_en).toHtmlEscaped().toStdString());
                QTextDocument document;
                document.setHtml(QString::fromStdString(html));
                sentence_ru = document.toPlainText().toStdString();
              } catch (const std::exception& e) {
                std::cerr << e.what() << "\n";
              }
            if (sentence_ru.empty() && remote())
              try {
                sentence_ru = openrouter.translate(sentence_en, r.previous);
              } catch (const std::exception& e) {
                std::cerr << e.what() << "\n";
              }
            if (sentence_ru.empty())
              client.translate(sentence_en, [&](const std::string& piece) {
                sentence_ru += piece;
              }, {}, refresh ? 0.3 : 0, r.previous);
            sentence_ru = QString::fromStdString(sentence_ru).remove("**").trimmed().toStdString();
            return sentence_ru;
        }, cancelled);
        deliver([sentence_ru](Popup* p) {
          p->show_fixed_translation(QString::fromStdString(sentence_ru));
        });
        try {
          align(target, id, request_id, deliver, sentence_en, r.phrase);
        } catch (const RequestCancelled&) {
          return;
        } catch (const std::exception& e) {
          std::cerr << "align: " << e.what() << "\n";
        }
        deliver([](Popup* p) { p->finish_translation(); });
        if (!r.define.empty())
          explain(id, request_id, deliver, r.define, r.define_pos, sentence_en);
      } catch (const std::exception& e) {
        deliver([msg = QString::fromStdString(e.what())](Popup* p) {
          p->set_translation_error(msg);
        });
      }
    }).detach();
  };

  popup->on_retranslate = [popup, last, translate] {
    if (const std::string shown = popup->sentence(); !shown.empty())
      last->previous.push_back(shown);
    if (last->previous.size() > 3)
      last->previous.erase(last->previous.begin());
    popup->restart_sentence();
    translate(*last, true);
  };

  // Recognizes the area again: a button over the cursor until a word is
  // clicked
  auto* improve = new QPushButton("Improve recognition", &window);
  improve->setObjectName("anki");
  improve->setStyleSheet(kPopupStyle);
  improve->setCursor(Qt::PointingHandCursor);
  improve->setToolTip("Recognize the area again and add the missed words");
  improve->adjustSize();
  {
    const QPoint at = cursor ? QPoint(cursor->x, cursor->y) / dpr
                             : QPoint(area.x + area.width / 2, area.y) / dpr;
    const int screen_w = screenshot.cols / dpr;
    improve->move(std::clamp(at.x() - improve->width() / 2, 0,
                             std::max(0, screen_w - improve->width())),
                  std::max(0, at.y() - improve->height() - 22));
  }

  // `sentence`: the word's sentence as indices of `words` (layout_sentence),
  // by default its context from the OCR
  auto on_word_click = [popup, request_id, selected, selected_word,
                        selected_rest, selected_seq, selected_marked, unselect,
                        words, order, buttons, translate, last, improve,
                        scan, &dict_error](QPushButton* btn, size_t i,
                                     std::vector<size_t> sentence = {}) {
    improve->hide();
    if (sentence.empty())
      sentence = sentence_of(*words, *order, i);
    const size_t at =
        std::find(sentence.begin(), sentence.end(), i) - sentence.begin();
    const std::string ocr_word = (*words)[i].text,
                      ocr_context = join_words(*words, sentence, 0,
                                               sentence.size());
#ifdef __MY_LOG__
    std::cout << "------>" << ocr_word << " | " << ocr_context << "\n\n";
#endif

    unselect();
    *selected = btn;
    *selected_word = i;
    *selected_seq = sentence;
    btn->setStyleSheet(kSelectedWordStyle);

    // Dictionary guesses are useful for lookup, not for rewriting names in text.
    const bool has_dict = dict_error.isEmpty();
    const std::string context = ocr_context;

    // Phrasal verb starting with the `head`-th word of the sentence: "FELL"
    // in "FELL FOR HER" is looked up and translated as "fall for", "sort" in
    // "sort it out" as "sort out". `parts` are the positions of its other
    // words in the sentence.
    struct Phrasal {
      std::optional<DictEntry> entry;
      std::string phrase;
      std::vector<size_t> parts;
    };
    auto find_phrasal = [&](size_t head) -> std::optional<Phrasal> {
      const std::string word = (*words)[sentence[head]].text,
                        bare = Dictionary::strip_punct(word);
      // up to 3 words of the object and 2 of the particle
      auto next = next_words(*words, sentence, head, 5);
      for (auto& w : next)
        w = dictionary.correct_word(w);
      auto lookup = [&](size_t gap) -> std::optional<Phrasal> {
        const std::vector<std::string> tail(next.begin() + gap, next.end());
        std::optional<DictEntry> entry;
        size_t taken = 0;
        if (auto phrasal = dictionary.lookup_phrasal(word, tail)) {
          entry = std::move(phrasal->first);
          taken = phrasal->second;
        } else if (auto wikt = lexicon.lookup_phrasal(
                       bare, tail, entry_headword(dictionary.lookup(word)))) {
          // "roll out": Wiktionary has it, the Russian dictionary not; its
          // entry for "roll" would be the wrong word
          entry = dictionary.lookup(wikt->first);
          taken = wikt->second;
        } else {
          return std::nullopt;
        }
        Phrasal p{std::move(entry), bare, {}};
        for (size_t k = 0; k < taken; ++k) {
          p.phrase += " " + tail[k];
          p.parts.push_back(head + 1 + gap + k);
        }
        return p;
      };
      if (auto p = lookup(0))
        return p;
      for (size_t gap = 1; gap <= 3 && gap < next.size(); ++gap)
        if (Dictionary::is_particle(next[gap]) &&
            object_gap({next.begin(), next.begin() + gap}))
          if (auto p = lookup(gap))
            return p;
      return std::nullopt;
    };

    std::string phrase = Dictionary::strip_punct(ocr_word);
    // A separated phrasal verb is marked in context as "sort it out".
    std::string marked;
    std::optional<DictEntry> entry;
    size_t head = at;
    std::vector<size_t> parts;
    std::optional<Phrasal> expression;
    std::string expression_lemma;
    std::vector<std::string> expression_words;
    for (size_t index : sentence)
      expression_words.push_back((*words)[index].text);
    if (auto match = find_expression(dictionary, lexicon, expression_words, at)) {
      expression = Phrasal{std::move(match->entry), match->phrase, {}};
      expression_lemma = match->lemma;
      head = match->start;
      for (size_t k = head + 1; k < head + match->length; ++k)
        expression->parts.push_back(k);
    }
    if (has_dict || expression) {
      std::optional<Phrasal> phrasal = expression ? expression : find_phrasal(at);
      // "out" of "sort it out" clicked: the verb is a few words before it
      if (!phrasal && Dictionary::is_particle(ocr_word))
        for (size_t back = 1; back <= 4 && back <= at && !phrasal; ++back) {
          auto p = find_phrasal(at - back);
          if (p && std::find(p->parts.begin(), p->parts.end(), at) !=
                       p->parts.end()) {
            phrasal = std::move(p);
            head = at - back;
          }
        }
      if (phrasal) {
        entry = std::move(phrasal->entry);
        phrase = phrasal->phrase;
        parts = phrasal->parts;
        // words in between: the whole span is marked
        if (parts.back() != head + parts.size())
          marked = Dictionary::strip_punct(
              join_words(*words, sentence, head, parts.back() + 1));
      } else {
        entry = dictionary.lookup(phrase);
      }
    }
    // the whole phrase is looked up and translated, and highlighted but by
    // the scanner: there only the word under the cursor is
    *selected_marked = {sentence[head]};
    for (size_t k : parts)
      selected_marked->push_back(sentence[k]);
    for (size_t w : *selected_marked)
      if (!scan && w != i && w < buttons->size()) {
        QPushButton* b = (*buttons)[w];
        b->setStyleSheet(kSelectedWordStyle);
        selected_rest->push_back(b);
      }
    // the word before, to tell "a book" from "to book"
    std::string prev;
    if (head > 0)
      prev = Dictionary::strip_punct((*words)[sentence[head - 1]].text);
    WordInfo info = lexicon.lookup(phrase, prev,
                                   expression_lemma.empty()
                                       ? entry_headword(entry)
                                       : expression_lemma);
    const bool define = info.needs_model();
    popup->show_word(btn->geometry(), phrase, context, entry, info, define,
                     dict_error, marked);
    // OpenRouter answers several requests at once, the local model on the CPU
    // one at a time: there it would hold up the sentence translation
    if (remote() && dict_error.isEmpty() && popup->needs_translations()) {
      popup->set_translations_pending();
      QPointer<Popup> target = popup;
      std::thread([word = popup->headword(), pos = info.pos, context,
                   shown = popup->shown(), target] {
        std::vector<Sense> senses;
        try {
          senses = openrouter.word_translations(
              word, pos, QString::fromStdString(context).simplified().toStdString(),
              [target, shown] {
                bool stale = false;
                QMetaObject::invokeMethod(
                    qApp,
                    [&] { stale = !target || target->shown() != shown; },
                    Qt::BlockingQueuedConnection);
                return stale;
              });
        } catch (const RequestCancelled&) {
          return;
        } catch (const std::exception& e) {
          std::cerr << "word translations: " << e.what() << "\n";
        }
        QMetaObject::invokeMethod(
            qApp,
            [=] {
              if (target)
                target->set_model_translations(shown, senses);
            },
            Qt::QueuedConnection);
      }).detach();
    }

    *last = {marked.empty() ? phrase : marked, context, {},
             define ? info.lemma : "", info.pos};
    translate(*last);
  };

  auto place_button = [dpr](QPushButton* btn, const Word& w) {
    auto [x1, y1, x2, y2] = w.box;
    btn->setGeometry(x1 / dpr - 3, y1 / dpr - 3, (x2 - x1) / dpr + 7,
                     (y2 - y1) / dpr + 7);
  };
  // Shift + hover: the card of the word under the cursor, as by a click. The
  // short pause skips the words the cursor only passes over on its way, each
  // of them would be a request.
  constexpr int kHoverDelayMs = 120;
  auto hovered = std::make_shared<QPointer<QPushButton>>();
  // the daemon reads the keyboards itself: Qt misses a Shift pressed before
  // the overlay opened
  auto shift_held = [shift_down] {
    return shift_down ? shift_down()
                      : bool(QGuiApplication::queryKeyboardModifiers() &
                             Qt::ShiftModifier);
  };
  auto* hover_timer = new QTimer(&window);
  hover_timer->setSingleShot(true);
  hover_timer->setInterval(kHoverDelayMs);
  QObject::connect(hover_timer, &QTimer::timeout, [=] {
    QPushButton* btn = hovered->data();
    if (!btn || !shift_held() || (*selected == btn && popup->isVisible()))
      return;
    // a button's index is its word's (see `words`)
    const auto it = std::find(buttons->begin(), buttons->end(), btn);
    if (it != buttons->end())
      on_word_click(btn, it - buttons->begin());
  });
  auto* hover = new HoverFilter(&window);
  hover->on_hover = [=](QPushButton* btn, bool entered) {
    if (entered) {
      *hovered = btn;
      if (shift_held())
        hover_timer->start();
    } else if (*hovered == btn) {
      *hovered = nullptr;
      hover_timer->stop();
    }
  };
  window.on_shift = [=](bool pressed) {
    if (pressed && *hovered)
      hover_timer->start();
    else if (!pressed)
      hover_timer->stop();
  };

  auto add_button = [&window, popup, buttons, words, place_button,
                     on_word_click, hover, word_style](size_t i) {
    QPushButton* btn = new QPushButton("", &window);
    place_button(btn, (*words)[i]);
    btn->setStyleSheet(word_style);
    btn->installEventFilter(hover);
    QObject::connect(btn, &QPushButton::clicked,
                     [btn, i, on_word_click] { on_word_click(btn, i); });
    btn->show();
    // the card stays on top of the words
    btn->stackUnder(popup);
    buttons->push_back(btn);
  };
  for (size_t i = 0; i < words->size(); ++i)
    add_button(i);
  // above the word boxes it may cover
  improve->raise();

  // Recognizes the area again at other settings and adds what the first pass
  // missed: 3x for small text, then straightened italics (comics). The card
  // is shown again if the sentence of its word has changed. `report` gets the
  // result: "+3 words", or the error.
  using Report = std::function<void(const QString& result, const QString& error)>;
  // The screenshot is copied (cv::Mat shares the pixels) and the result is
  // delivered to the popup, not qApp: in the daemon the overlay may be closed
  // before the recognition ends, then the result is dropped with the popup.
  auto improve_ocr = [popup, &parser, screenshot, area, words, order, buttons,
                      place_button, add_button, selected, selected_word,
                      on_word_click](Report report) {
    std::thread([=, &parser] {
      std::vector<Word> extra;
      QString error;
      try {
        std::lock_guard lock(parser.mutex);
        for (Parser::Options o : {Parser::Options{3.0, 0.0},
                                  Parser::Options{2.0, 0.15}}) {
          parser.process(screenshot(area), area.tl(), o);
          const auto& w = parser.get_words();
          extra.insert(extra.end(), w.begin(), w.end());
        }
      } catch (const std::exception& e) {
        error = QString::fromStdString(e.what());
      }
      QMetaObject::invokeMethod(
          popup,
          [=, extra = std::move(extra)]() mutable {
            if (!error.isEmpty()) {
              report("OCR failed", error);
              return;
            }
            const size_t before = words->size(), sel = *selected_word;
            const std::string old_text = (*words)[sel].text,
                              old_context = (*words)[sel].context;
            int added = 0;
            for (size_t i : merge_words(*words, *order, std::move(extra))) {
              if (i >= before) {
                add_button(i);
                ++added;
              } else {
                place_button((*buttons)[i], (*words)[i]);
              }
            }
            if (popup->isVisible() && *selected &&
                ((*words)[sel].text != old_text ||
                 (*words)[sel].context != old_context))
              on_word_click(selected->data(), sel);
            report(added ? QString("+%1 words").arg(added)
                         : QString("Nothing new"),
                   "");
          },
          Qt::QueuedConnection);
    }).detach();
  };

  QObject::connect(improve, &QPushButton::clicked, [improve, improve_ocr] {
    improve->setEnabled(false);
    improve->setText("Recognizing…");
    improve->adjustSize();
    QPointer<QPushButton> target = improve;
    improve_ocr([target](const QString& result, const QString& error) {
      if (!target)
        return;
      target->setText(result);
      if (!error.isEmpty())
        target->setToolTip(error);
      target->setEnabled(true);
      target->adjustSize();
      target->raise();
    });
  });

  popup->on_improve_ocr = [popup, improve_ocr] {
    popup->set_improve_state("Recognizing…", false, "");
    QPointer<Popup> target = popup;
    improve_ocr([target](const QString& result, const QString& error) {
      if (target)
        target->set_improve_state(result, true,
                                  error.isEmpty() ? "Recognize the area again"
                                                  : error);
    });
  };

  // Another sentence around the selected word, each press of R the next one:
  // from the layout (layout_sentence), from it up to . ! ? only, with subtitle
  // line spacing, the OCR's own
  window.on_rebuild_context = [popup, words, order, selected, selected_word,
                               selected_seq, on_word_click] {
    if (!*selected || !popup->isVisible())
      return;
    const size_t i = *selected_word;
    std::vector<std::vector<size_t>> variants;
    auto text = [&](const std::vector<size_t>& seq) {
      return join_words(*words, seq, 0, seq.size());
    };
    for (auto seq : {layout_sentence(*words, i, true),
                     layout_sentence(*words, i, false),
                     layout_sentence(*words, i, false, 2.0),
                     sentence_of(*words, *order, i)})
      if (std::none_of(variants.begin(), variants.end(),
                       [&](const auto& v) { return text(v) == text(seq); }))
        variants.push_back(std::move(seq));

    const std::string current = text(*selected_seq);
    size_t at = 0;
    while (at < variants.size() && text(variants[at]) != current)
      ++at;
    // the current one is the first if it is none of them
    const size_t next = at < variants.size() ? (at + 1) % variants.size() : 0;
    if (variants.size() < 2 && at < variants.size()) {
      popup->set_improve_state("No other", true, kImproveTip);
      return;
    }
    on_word_click(selected->data(), i, variants[next]);
  };
  popup->on_rebuild_context = window.on_rebuild_context;

  QEventLoop loop;
  window.on_close = [&loop] { loop.quit(); };
  window.show();

  if (scan) {
    // the card of the word under the cursor right away: Shift is still held
    if (cursor) {
      const QPoint at = QPoint(cursor->x, cursor->y) / dpr;
      for (size_t i = 0; i < buttons->size(); ++i)
        if ((*buttons)[i]->geometry().contains(at)) {
          *hovered = (*buttons)[i];
          on_word_click((*buttons)[i], i);
          break;
        }
    }
    // Shift from the keyboards, not Qt's key events (see shift_held)
    auto* shift_poll = new QTimer(&window);
    auto was_down = std::make_shared<bool>(true);
    QObject::connect(shift_poll, &QTimer::timeout, [=, &window] {
      const bool down = shift_held();
      if (down == *was_down)
        return;
      *was_down = down;
      window.on_shift(down);
      // nothing to read: the overlay would only take the clicks
      if (!down && !popup->isVisible())
        window.on_close();
    });
    shift_poll->start(20);
  }
  loop.exec();
}
