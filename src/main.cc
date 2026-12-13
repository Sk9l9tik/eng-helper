#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

#include "Hotkey.h"
#include "UI.h"

cv::Mat make_screenshot() {
  std::unique_ptr<FILE, int (*)(FILE*)> pipe(popen("grim -t ppm -", "r"),
                                             pclose);
  if (!pipe)
    throw std::runtime_error("Failed to run grim");

  std::vector<uchar> buf;
  uchar chunk[1 << 16];
  size_t n;
  while ((n = fread(chunk, 1, sizeof(chunk), pipe.get())) > 0)
    buf.insert(buf.end(), chunk, chunk + n);

  return cv::imdecode(buf, cv::IMREAD_COLOR);
}

// Cursor position on the screen, from Hyprland
std::optional<cv::Point> cursor_pos() {
  std::unique_ptr<FILE, int (*)(FILE*)> pipe(
      popen("hyprctl cursorpos 2>/dev/null", "r"), pclose);
  int x, y;
  if (!pipe || fscanf(pipe.get(), "%d, %d", &x, &y) != 2)
    return std::nullopt;
  return cv::Point(x, y);
}

// Only the text around the cursor is recognized: recognition time grows with
// the amount of text, and a full screen of it takes several times longer. The
// whole screenshot is still taken (it is cheap) for the Anki picture.
// Assumes scale 1: hyprctl gives logical coordinates, grim physical pixels.
constexpr int kOcrSize = 800;

cv::Rect ocr_area(const cv::Mat& screen, std::optional<cv::Point> cursor) {
  const cv::Rect all(0, 0, screen.cols, screen.rows);
  if (!cursor)
    return all;
  cv::Rect area(cursor->x - kOcrSize / 2, cursor->y - kOcrSize / 2, kOcrSize,
                kOcrSize);
  // near an edge the square moves inside rather than shrinks
  area.x = std::clamp(area.x, 0, std::max(0, screen.cols - kOcrSize));
  area.y = std::clamp(area.y, 0, std::max(0, screen.rows - kOcrSize));
  area &= all;

  // Text lines the square cuts are taken whole, so words are not cut in half
  // and the sentence around the clicked word is all there. Letters and words
  // of a line are merged into one blob; tall blobs are pictures, not lines.
  // On a video frame the edges of the picture are as contrasty as pale text
  // and a subtitle line merges with them ("How do I" of "How do I know you
  // two are legit" was lost): it is looked for again at a higher contrast.
  cv::Mat gray;
  cv::cvtColor(screen, gray, cv::COLOR_BGR2GRAY);
  const cv::Mat norm = Parser::dark_text_on_light(gray);
  constexpr int max_line_height = 100;
  cv::Rect out = area;
  for (int contrast : {40, 100}) {
    cv::Mat text;
    cv::threshold(norm, text, 255 - contrast, 255, cv::THRESH_BINARY_INV);
    cv::dilate(text, text,
               cv::getStructuringElement(cv::MORPH_RECT, cv::Size(25, 3)));
    cv::Mat labels, stats, centroids;
    const int n =
        cv::connectedComponentsWithStats(text, labels, stats, centroids);
    for (int i = 1; i < n; ++i) {
      const cv::Rect blob(stats.at<int>(i, cv::CC_STAT_LEFT),
                          stats.at<int>(i, cv::CC_STAT_TOP),
                          stats.at<int>(i, cv::CC_STAT_WIDTH),
                          stats.at<int>(i, cv::CC_STAT_HEIGHT));
      if (blob.height <= max_line_height && (blob & area).area() > 0)
        out |= blob;
    }
  }
  // a little room around the letters
  constexpr int pad = 4;
  out.x -= pad;
  out.y -= pad;
  out.width += 2 * pad;
  out.height += 2 * pad;
  return out & all;
}

// Recognized words in the area around the cursor; `area` gets the area
std::vector<Word> recognize(Parser& parser, const cv::Mat& img,
                            std::optional<cv::Point> cursor, cv::Rect& area) {
  area = ocr_area(img, cursor);
  std::lock_guard lock(parser.mutex);
  parser.process(img(area), area.tl());
  parser.save_detected_words("/tmp/all_words.txt");
  return parser.get_words();
}

// How long Shift is held before the overlay of the daemon shows up: none, it
// opens on the press
constexpr std::chrono::milliseconds kShiftHold(150);

const char* kUsage = R"(Usage: EngHelper [--once | --daemon] [--local]

  --once     show the overlay for the current screen, quit when it is closed
             (default)
  --daemon   stay in the background, show the overlay when Shift is held
             alone; needs the input group to read the keyboards
  --local    definitions and "↻" from the local ollama model, not OpenRouter
  -h, --help this text
)";

int main(int argc, char** argv) {
  bool daemon = false, local_model = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--once")
      daemon = false;
    else if (arg == "--daemon")
      daemon = true;
    else if (arg == "--local")
      local_model = true;
    else if (arg == "-h" || arg == "--help") {
      std::fputs(kUsage, stdout);
      return 0;
    } else {
      std::fprintf(stderr, "Unknown option: %s\n\n%s", argv[i], kUsage);
      return 2;
    }
  }

  // Parser runs a tesseract instance per core (see Parser::process); OpenMP
  // threads inside each instance oversubscribe the cores: recognition takes
  // ~1.1 s instead of ~0.3 s. libgomp reads OMP_THREAD_LIMIT when it is loaded,
  // before main, so setenv alone has no effect: the process restarts itself
  // with the variable set. If exec fails, it just runs slower.
  if (const char* omp = getenv("OMP_THREAD_LIMIT");
      !omp || std::string_view(omp) != "1") {
    setenv("OMP_THREAD_LIMIT", "1", 1);
    execv("/proc/self/exe", argv);
  }

  if (daemon) {
    // the models stay loaded: the overlay takes only the capture and the
    // recognition
    Parser parser(TESSDATA_FAST_DIR);
    QApplication app(argc, argv);
    QApplication::setStyle("Fusion");
    app.setQuitOnLastWindowClosed(false);

    // a hold while the overlay is shown is ignored
    std::atomic<bool> active = false;
    ShiftHold hotkey(kShiftHold, [&] {
      if (active.exchange(true))
        return;
      QMetaObject::invokeMethod(
          &app,
          [&] {
            try {
              const cv::Mat img = make_screenshot();
              const auto cursor = cursor_pos();
              cv::Rect area;
              auto words = recognize(parser, img, cursor, area);
              draw_interface(img, parser, std::move(words), area, cursor,
                             local_model, [&] { return hotkey.shift_down(); });
            } catch (const std::exception& e) {
              std::cerr << "EngHelper: " << e.what() << "\n";
            }
            active = false;
          },
          Qt::QueuedConnection);
    });
    std::thread([&] { hotkey.run(); }).detach();
    return app.exec();
  }

  // tesseract models load while the screen is captured, and recognition runs
  // while Qt starts
  auto parser = std::async(std::launch::async, [] {
    return std::make_unique<Parser>(TESSDATA_FAST_DIR);
  });

  cv::Mat img = make_screenshot();

  const auto cursor = cursor_pos();
  cv::Rect area;
  auto recognized = std::async(std::launch::async, [&] {
    auto p = parser.get();
    auto words = recognize(*p, img, cursor, area);
    return std::make_pair(std::move(p), std::move(words));
  });

  QApplication app(argc, argv);
  // Kvantum (QT_STYLE_OVERRIDE) blurs translucent windows and hides what's
  // under the overlay
  QApplication::setStyle("Fusion");

  auto [p, words] = recognized.get();
  draw_interface(img, *p, std::move(words), area, cursor, local_model);

  return 0;
}
