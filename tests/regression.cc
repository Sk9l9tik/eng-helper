#include "../src/UI.cc"

#include <QApplication>
#include <QTemporaryDir>

#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

void require(bool condition, const char* message) {
  if (!condition)
    throw std::runtime_error(message);
}

void popup_regression() {
  QWidget parent;
  parent.resize(1280, 900);
  Popup popup(&parent);
  const QRect anchor(100, 100, 80, 30);
  const std::string context = "He let the cat out of the bag today.";
  const std::string sentence = "  Он выдал все секреты раньше времени — сегодня.  ";
  const QString fixed = QString::fromStdString(sentence);
  const QString aligned = "выдал все секреты раньше времени";
  require(aligned.size() > fixed.size() / 2,
          "fixture alignment must cover more than half the sentence");

  popup.show_word(anchor, "let the cat out of the bag", context, std::nullopt,
                  WordInfo{}, false, {});
  popup.show_fixed_translation(fixed);
  require(popup.sentence() == sentence, "fixed translation changed sentence bytes");
  require(popup.marked_sentence() == sentence,
          "fixed translation unexpectedly marked text");

  for (const QString& invalid : {QString(), QString("секрет"),
                                 QString("раскрыл тайну")}) {
    popup.set_aligned(invalid);
    require(popup.sentence() == sentence, "invalid alignment changed sentence bytes");
    require(popup.marked_sentence() == sentence,
            "invalid alignment added markup");
  }

  popup.set_aligned(aligned.toUpper());
  const std::string marked =
      "  Он **выдал все секреты раньше времени** — сегодня.  ";
  require(popup.sentence() == sentence, "long alignment changed sentence bytes");
  require(popup.marked_sentence() == marked,
          "long alignment did not preserve original text with markup");
  popup.set_aligned("раскрыл тайну");
  require(popup.sentence() == sentence, "paraphrase changed sentence bytes");
  require(popup.marked_sentence() == marked,
          "paraphrase replaced a valid alignment");

  popup.show_word(anchor, "today", context, std::nullopt, WordInfo{}, false, {});
  popup.show_fixed_translation(fixed);
  require(popup.sentence() == sentence, "switching words changed fixed sentence");
  require(popup.marked_sentence() == sentence,
          "switching words retained the previous alignment");
  popup.set_aligned("сегодня");
  require(popup.sentence() == sentence, "new alignment changed sentence bytes");
  require(popup.marked_sentence() ==
              "  Он выдал все секреты раньше времени — **сегодня**.  ",
          "switching words did not update only the markup");

  WordInfo verb;
  verb.lemma = "ditch";
  verb.pos = "verb";
  popup.show_word(anchor, "ditched", "At least we ditched the monster, right?",
                  std::nullopt, verb, false, {});
  popup.show_fixed_translation("По крайней мере, мы избавились от монстра, верно?");
  popup.set_aligned("избавились");
  require(popup.marked_sentence() ==
              "По крайней мере, мы **избавились** от монстра, верно?",
          "single-word alignment included the object");
  const auto word_note = popup.note();
  require(word_note.word == "ditch" &&
              word_note.sentence.find("<b>ditched</b> the monster") != std::string::npos &&
              word_note.in_context.find("<b>избавились</b> от монстра") != std::string::npos,
          "Anki single-word note included neighboring words");

  popup.show_word(anchor, "participated", "We participated yesterday.",
                  std::nullopt, WordInfo{}, false, {});
  popup.show_fixed_translation("Мы приняли участие вчера.");
  popup.set_aligned("приняли участие");
  require(popup.marked_sentence() == "Мы **приняли участие** вчера.",
          "multiword Russian lexical equivalent was truncated");

  WordInfo idiom;
  idiom.lemma = "spill the beans";
  popup.show_word(anchor, "spilled the beans", "He spilled the beans yesterday.",
                  std::nullopt, idiom, false, {});
  popup.show_fixed_translation("Он выдал секрет вчера.");
  popup.set_aligned("выдал секрет");
  const auto expression_note = popup.note();
  require(expression_note.word == "spill the beans" &&
              expression_note.sentence == "He <b>spilled the beans</b> yesterday." &&
              expression_note.in_context.find("<b>выдал секрет</b>") != std::string::npos,
          "Anki did not retain the full expression and its translation");
}

void lexicon_regression() {
  QTemporaryDir dir;
  require(dir.isValid(), "could not create lexicon fixture directory");
  std::ofstream fixture(dir.filePath("wiktionary.tsv").toStdString());
  fixture << "let the cat out of the bag\tverb\t\t\t\t\t\t\treveal a secret\n"
          << "meets the eye\tphrase\t\t\t\t\t\t\tappears\n"
          << "more than meets the eye\tphrase\t\t\t\t\t\t\tmore than apparent\n"
          << "spill the beans\tverb\t\t\t\t\t\t\treveal a secret\n"
          << "spilled\tverb\tspill\tsimple past\t\t\t\t\t\n";
  fixture.close();
  require(bool(fixture), "could not write lexicon fixture");

  Lexicon lexicon;
  require(lexicon.load(dir.path().toStdString()), "could not load lexicon fixture");
  require(lexicon.lookup_expression("LeT THE Cat OuT of THE Bag"),
          "mixed-case long expression was not found");
  require(!lexicon.lookup_expression("let the cat out"),
          "partial expression was treated as an exact match");
  require(!lexicon.lookup_expression("a blessing in disguise"),
          "absent expression was found");
  Dictionary dictionary;
  const std::vector<std::string> words{
      "there's", "a", "lot", "more", "than", "meets", "the", "eye", "with", "you."};
  for (size_t at = 3; at <= 7; ++at) {
    const auto match = find_expression(dictionary, lexicon, words, at);
    require(match && match->start == 3 && match->length == 5,
            "selection did not find longest containing expression");
  }
  require(!find_expression(dictionary, lexicon, words, 8),
          "word outside expression selected it");
  require(bool(find_expression(dictionary, lexicon,
                               {"More", "than", "meets", "the", "eye."}, 4)),
          "case or trailing punctuation prevented expression matching");
  const std::vector<std::string> inflected{"He", "spilled", "the", "beans", "yesterday."};
  for (size_t at = 1; at <= 3; ++at) {
    const auto match = find_expression(dictionary, lexicon, inflected, at);
    require(match && match->start == 1 && match->length == 3 &&
                match->phrase == "spilled the beans" && match->lemma == "spill the beans",
            "inflected idiom did not retain its full surface and dictionary forms");
    const auto info = lexicon.lookup(match->phrase, "He", match->lemma);
    require(info.lemma == "spill the beans", "idiom lookup fell back to a single word");
  }
  require(!find_expression(dictionary, lexicon,
                           {"At", "least", "we", "ditched", "the", "monster,"}, 3),
          "ordinary verb and object were selected as an expression");
}

void context_regression() {
  const std::vector<std::string> text{
      "Yeah,", "can", "you", "wrangle", "me", "up", "some", "Ding", "Dongs,", "darling?"};
  std::vector<Word> words;
  int x = 10;
  for (size_t i = 0; i < text.size(); ++i) {
    const int width = int(text[i].size()) * 14;
    const int y = i < 3 ? 100 : 102;
    words.push_back({text[i], Rect(x, y, x + width, y + 38), 0,
                     i < 3 ? 0 : 1, Rect(10, y, 1200, y + 40), 95, {}});
    x += width + 12;
  }
  stitch_paragraphs(words);
  build_contexts(words);
  const std::string expected = "Yeah, can you wrangle me up some Ding Dongs, darling?";
  for (const auto& word : words)
    require(word.context == expected, "subtitle context lost words across OCR paragraphs");
  Word separate = words.back();
  separate.box.x1 += 300;
  separate.box.x2 += 300;
  require(!continues(words.back(), separate, 40), "separate columns were joined");
  require(!continues(words[3], words[2], 40), "backwards row order was joined");
  std::vector<Word> fragments{
      {"First", Rect(10, 100, 70, 140), 0, 0, Rect(10, 100, 70, 140), 95, {}},
      {"continues.", Rect(10, 150, 150, 190), 0, 1, Rect(10, 150, 150, 190), 95, {}},
      {"part", Rect(82, 102, 130, 142), 0, 2, Rect(82, 102, 130, 142), 95, {}}};
  stitch_paragraphs(fragments);
  require(fragments[0].text == "First" && fragments[1].text == "part" &&
              fragments[2].text == "continues.",
          "lower subtitle row displaced same-row continuation");
  build_contexts(fragments);
  for (const auto& fragment : fragments)
    require(fragment.context == "First part continues.", "reordered subtitle lost context");
}

void cache_regression() {
  SentenceTranslations cache;
  int calls = 0;
  auto produce = [&] { ++calls; return std::string("Первый перевод"); };
  auto active = [] { return false; };
  require(cache.get("context", false, produce, active) == "Первый перевод",
          "initial translation missing");
  require(cache.get("context", false, produce, active) == "Первый перевод" && calls == 1,
          "selection translated same context again");
  cache.get("context", true, [] { return std::string("Другой перевод"); }, active);
  require(cache.get("context", false, produce, active) == "Другой перевод" && calls == 1,
          "explicit retranslation was not retained");
  try {
    cache.get("context", true, []() -> std::string { throw std::runtime_error("offline"); }, active);
  } catch (const std::runtime_error&) {}
  require(cache.get("context", false, produce, active) == "Другой перевод",
          "failed refresh discarded cached translation");
  try {
    cache.get("stale", false, produce, [] { return true; });
    require(false, "stale request was not cancelled");
  } catch (const RequestCancelled&) {}
  require(calls == 1, "stale request invoked translator");
  cache.get("other context", false, produce, active);
  require(calls == 2, "different context reused wrong translation");
  SentenceTranslations concurrent;
  std::atomic<int> produced{0};
  auto slow = [&] {
    ++produced;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return std::string("Один перевод");
  };
  std::thread first([&] { concurrent.get("same", false, slow, active); });
  std::thread second([&] { concurrent.get("same", false, slow, active); });
  first.join();
  second.join();
  require(produced == 1, "concurrent selections translated twice");
}

} // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  try {
    popup_regression();
    lexicon_regression();
    cache_regression();
    context_regression();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
