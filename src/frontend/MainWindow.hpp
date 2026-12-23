#ifndef RECORD_DEVICE_APP_FRONTEND_MAIN_WINDOW_HPP
#define RECORD_DEVICE_APP_FRONTEND_MAIN_WINDOW_HPP

#include "AiSummary.hpp"
#include "MjpegClient.hpp"
#include "RecorderController.hpp"

#include <QImage>
#include <QMainWindow>

class QButtonGroup;
class QFrame;
class QGridLayout;
class QLabel;
class QListWidget;
class QPushButton;
class QStackedWidget;

namespace frontend {

// 按比例居中显示最新一帧，没有画面时显示提示文字
class PreviewView : public QWidget {
public:
    explicit PreviewView(QWidget *parent = nullptr);

    void showFrame(const QImage &image);
    void showMessage(const QString &message);  // 同时清掉旧画面，避免把停住的画面当成实时画面

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QImage image_;
    QString message_;
};

// 只负责显示和转发点击，录像流程都在 RecorderController 里
class MainWindow : public QMainWindow {
public:
    explicit MainWindow(const ControllerConfig &config, QWidget *parent = nullptr);

    RecorderController &controller() { return controller_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    QWidget *buildMainPage();
    QWidget *buildTopBar();
    QWidget *buildPreviewPanel();
    QWidget *buildSidePanel();
    QWidget *buildConfigPage();
    QLabel *addInfoRow(QGridLayout *grid, const QString &title, const char *name);

    void refreshView();
    void refreshHit();
    void refreshPreview();
    void openConfigPage();
    void applySettings();

    QString stateText() const;
    QString lastRecordText() const;

    const bool mock_;
    RecorderController controller_;
    MjpegClient preview_client_;
    AiSummary ai_summary_;

    QStackedWidget *pages_ = nullptr;
    PreviewView *preview_ = nullptr;
    QListWidget *profile_list_ = nullptr;
    QButtonGroup *preroll_buttons_ = nullptr;  // 每个按钮的编号就是秒数
    QLabel *top_info_ = nullptr;
    QLabel *live_badge_ = nullptr;
    QLabel *duration_ = nullptr;
    QLabel *stream_badge_ = nullptr;
    QLabel *hit_ = nullptr;
    QLabel *state_ = nullptr;
    QLabel *last_record_ = nullptr;
    QLabel *profile_ = nullptr;
    QLabel *video_ = nullptr;
    QLabel *capture_ = nullptr;
    QLabel *camera_ = nullptr;
    QLabel *audio_ = nullptr;
    QLabel *preview_state_ = nullptr;
    QLabel *ai_ = nullptr;
    QLabel *storage_ = nullptr;
    QLabel *temperature_ = nullptr;
    QLabel *message_ = nullptr;
    QPushButton *start_button_ = nullptr;
    QPushButton *stop_button_ = nullptr;
    QPushButton *mark_button_ = nullptr;
    QPushButton *profile_button_ = nullptr;
    QPushButton *refresh_button_ = nullptr;
};

}  // namespace frontend

#endif
