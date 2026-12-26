#pragma once
#include <QQuickItem>
#include <QtQml/qqmlregistration.h>
#include <memory>
#include <mutex>
#include <vector>

class XmbSimulator;
struct XmbChannel;

// Live original background for Qt Quick. The CPU/SPU simulation runs on its own
// thread and context; the original pass graph renders on the scene-graph thread.
class XmbItem : public QQuickItem {
    Q_OBJECT
    QML_NAMED_ELEMENT(XmbBackground)
    // Directory with shaders/, reference/, cpu/ and spline/original-ls.bin.
    Q_PROPERTY(QString dataDirectory READ dataDirectory WRITE setDataDirectory NOTIFY sourceChanged)
    // Original override set: "", "day", "night", "yoake" or "higure".
    Q_PROPERTY(QString preset READ preset WRITE setPreset NOTIFY sourceChanged)
    // 1-12, or 0 to follow the system calendar.
    Q_PROPERTY(int month READ month WRITE setMonth NOTIFY timeChanged)
    // 0-24, or negative to follow the system clock.
    Q_PROPERTY(double hour READ hour WRITE setHour NOTIFY timeChanged)
    Q_PROPERTY(bool running READ running WRITE setRunning NOTIFY runningChanged)
    // Frames per second (10-60); the simulation itself stays real-time. One simulation serves
    // every screen, so the last screen to set it decides.
    Q_PROPERTY(int frameRate READ frameRate WRITE setFrameRate NOTIFY frameRateChanged)
    // Multi-screen scene axis: "auto" (snap to level/upright within 20 degrees), "level" or "exact".
    // One simulation serves every screen, so the last screen to set it decides.
    Q_PROPERTY(QString sceneAxis READ sceneAxis WRITE setSceneAxis NOTIFY sceneAxisChanged)
    // The cursor nudging the flakes and the weave (not on the console).
    Q_PROPERTY(bool cursor READ cursor WRITE setCursor NOTIFY cursorChanged)
    // Number of sparkles: 1 is the console's, 0 none, up to 2.
    Q_PROPERTY(double sparkleAmount READ sparkleAmount WRITE setSparkleAmount NOTIFY sparkleAmountChanged)
    // Sparkle intensity: 1 is the console's, 0 draws none, up to 2.
    Q_PROPERTY(double sparkles READ sparkles WRITE setSparkles NOTIFY sparklesChanged)
    // Set where the item is a desktop window's wallpaper: a window that is not shown yet then
    // gets no depth and stencil buffer (5 bytes per pixel of video memory). Qt Quick does not
    // use the depth buffer around this item, and the stencil buffer only to clip rotated items.
    Q_PROPERTY(bool trimWindow MEMBER trimWindow_)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
public:
    explicit XmbItem(QQuickItem* parent = nullptr);
    ~XmbItem() override;

    QString dataDirectory() const { return dataDirectory_; }
    void setDataDirectory(const QString& directory);
    QString preset() const { return preset_; }
    void setPreset(const QString& preset);
    int month() const { return month_; }
    void setMonth(int month);
    double hour() const { return hour_; }
    void setHour(double hour);
    bool running() const { return running_; }
    void setRunning(bool running);
    int frameRate() const { return frameRate_; }
    QString sceneAxis() const { return sceneAxis_; }
    bool cursor() const { return cursor_; }
    void setCursor(bool enabled);
    void setSceneAxis(const QString& mode);
    void setFrameRate(int rate);
    double sparkleAmount() const { return sparkleAmount_; }
    void setSparkleAmount(double amount);
    double sparkles() const { return sparkles_; }
    void setSparkles(double scale);
    QString error() const { return error_; }

    std::shared_ptr<XmbChannel> channel() const;
    QRectF desktopArea() const;   // physical (mm); read by the scene-graph renderer
    Q_INVOKABLE void fail(const QString& message);
    void frameReady();   // the simulation finished a frame (GUI thread)
signals:
    void sourceChanged();
    void timeChanged();
    void runningChanged();
    void frameRateChanged();
    void sceneAxisChanged();
    void cursorChanged();
    void sparkleAmountChanged();
    void sparklesChanged();
    void errorChanged();
protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData* data) override;
    void componentComplete() override;
    void geometryChange(const QRectF& next, const QRectF& previous) override;
    void itemChange(ItemChange change, const ItemChangeData& data) override;
private:
    void restart();
    void areaChanged();
    void samplePointer();
    void trackPointer();
    mutable std::mutex areaMutex_;
    QRectF area_;
    std::vector<QMetaObject::Connection> layoutConnections_, screenConnections_;
    QString dataDirectory_, preset_, error_;
    int month_ = 0;
    double hour_ = -1;
    bool running_ = true, trimWindow_ = false;
    int frameRate_ = 60;
    QString sceneAxis_ = QStringLiteral("auto");
    bool cursor_ = true;
    double sparkles_ = 1, sparkleAmount_ = 1;
    int retryDelay_ = 2;
    std::shared_ptr<XmbSimulator> simulator_;
};
