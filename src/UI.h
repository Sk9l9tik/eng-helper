#ifndef __APPUI__
#define __APPUI__

#include <QApplication>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QString>
#include <QVBoxLayout>
#include <QWidget>
#include <atomic>
#include <functional>
#include <memory>
#include <qapplication.h>
#include <qpushbutton.h>
#include <qwidget.h>
#include <optional>
#include <string>
#include <thread>

#include <LayerShellQt/Window>

#include <opencv2/core.hpp>

#include "Anki.h"
#include "Audio.h"
#include "Dictionary.h"
#include "LLM.h"
#include "OpenRouter.h"
#include "Yandex.h"
#include "Parser.h"
#include "WordInfo.h"

#undef __MY_LOG__ // disable logs

// Shows the overlay and returns when it is closed (Esc). `words`: what
// `parser` has recognized in `area` of the screenshot; the parser is used
// again to recognize the area better on request. `cursor` is where the mouse
// was. `local_model`: the definitions and "↻" come from the local model, not
// from OpenRouter.
// `shift_down` (the daemon, opened by holding Shift): the overlay works as a
// scanner, like Yomitan: the words are not outlined, only the one under the
// cursor is highlighted while Shift is held, and its card is shown; Shift
// released with no card, or a click on empty space, closes the overlay.
void draw_interface(const cv::Mat& screenshot, Parser& parser,
                    std::vector<Word> words, cv::Rect area,
                    std::optional<cv::Point> cursor, bool local_model,
                    std::function<bool()> shift_down = {});

#endif // __APPUI__
