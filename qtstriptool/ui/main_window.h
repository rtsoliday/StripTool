#pragma once
#include "core/model.h"
#include "services/export_service.h"
#include <QHash>
#include <QMainWindow>
#include <QPoint>
#include <QSet>
#include <QString>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
class QMenu;
class QTimer;
namespace striptool {
class AcquisitionManager;
class ChannelAccessProvider;
class ControlsWindow;
class CpuUsageProvider;
class HistoryProvider;
class PlotWidget;
class MainWindow final : public QMainWindow {
public:
  explicit MainWindow(QWidget* parent = nullptr);
  explicit MainWindow(StripToolModel model, QWidget* parent = nullptr);
  ~MainWindow() override;

  const StripToolModel& model() const { return model_; }
  PlotWidget* plotWidget() const { return plotWidget_; }
  ControlsWindow* controlsWindow() const { return controlsWindow_.get(); }
  void startAcquisition();
  void stopAcquisition();
  void restartAcquisition();
  void showControls();
  bool openConfiguration(const QString& path, QString* error = nullptr);
  bool saveConfiguration(const QString& path, QString* error = nullptr);
  bool exportData(const QString& path, ExportFormat format, QString* error = nullptr) const;
  bool saveSnapshot(const QString& path, QString* error = nullptr) const;
  bool saveSnapshot(const QString& path, const QString& defaultFormat,
                    QString* error = nullptr) const;
  void setHistoryProvider(std::unique_ptr<HistoryProvider> provider);

private:
  void applyModel();
  void updateWindowTitle();
  void updateRecentFiles(const QString& path = {});
  void requestHistory();
  void requestRecentHistory(std::size_t curve, const std::string& channel);
  void requestAutomaticHistory(std::size_t curve, TimeRange range);
  void extendHistoryToView();
  void cancelHistoryRequests(std::optional<std::size_t> curve = std::nullopt);

  StripToolModel model_;
  PlotWidget* plotWidget_ = nullptr;
  QMenu* recentMenu_ = nullptr;
  QMenu* plotMenu_ = nullptr;
  QPoint contextPlotPosition_;
  std::unique_ptr<ControlsWindow> controlsWindow_;
  std::unique_ptr<ChannelAccessProvider> channelAccess_;
  std::unique_ptr<CpuUsageProvider> cpuUsage_;
  std::unique_ptr<HistoryProvider> historyProvider_;
  std::unique_ptr<AcquisitionManager> channelAcquisition_;
  std::unique_ptr<AcquisitionManager> cpuAcquisition_;
  std::array<quint64, kMaximumCurves> channelIds_{};
  std::array<bool, kMaximumCurves> localChannels_{};
  std::array<std::string, kMaximumCurves> acquiredNames_{};
  // Buffer generation last copied to the plot; 0 forces the next copy.
  std::array<std::uint64_t, kMaximumCurves> refreshedGenerations_{};
  QHash<quint64, std::size_t> historyRequests_;
  QSet<quint64> automaticHistoryRequests_;
  QHash<quint64, TimeRange> historyRanges_;
  // Keep the most recent separate historical selection distinct from the
  // continuous span ending at the live data. Both have bounded storage.
  struct HistoryCoverage {
    std::chrono::system_clock::time_point liveStart;
    std::optional<TimeRange> selection;
    void include(TimeRange range);
    std::optional<TimeRange> extension(TimeRange view) const;
  };
  std::array<std::optional<HistoryCoverage>, kMaximumCurves> historyCoverage_{};
  QTimer* historyExtensionTimer_ = nullptr;
  bool acquisitionRunning_ = false;
};
}
