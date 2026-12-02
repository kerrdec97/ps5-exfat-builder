#pragma once

// PS5 connect › Mounters › Kraken Mount ("kraken"): for consoles that run
// Kraken Mount (quer3q/kraken-mount) instead of ShadowMount+.
//
//   * whether it answered the service check (version, web port), set by the
//     page (setDetected);
//   * the runtime for packed games: /data/krakenmount/ampr/libSceAmpr.sprx
//     read over FTP and compared with the bundled ampr-emu-ng, and Install
//     to put the bundled one there (integration/MounterRuntime.h);
//   * config.toml as text with a check of its flat TOML format
//     (connect/ps5/KrakenMount.h), loaded and saved over FTP.
//
// Console work runs on a pool thread over its own FTP connection
// (ConsoleToolTab).

#include "app/pages/ps5/ConsoleToolTab.h"
#include "engines/integration/MounterRuntime.h"

#include <optional>

class QPlainTextEdit;

namespace fw::pages {

class KrakenTab : public ConsoleToolTab {
    Q_OBJECT
public:
    KrakenTab(AppContext& ctx, EndpointFn endpointFn, QWidget* parent = nullptr);
    void applyDemo() override;
    void clearDemo() override;

    // From the page's service check: Kraken Mount answered (version may be
    // empty) on `port`, or (port 0) it did not.
    void setDetected(const QString& version, quint16 port);
    bool isDetected() const { return m_port != 0; }

    // Test hooks (no dialogs). False when nothing was started.
    bool checkRuntime();
    bool installRuntime();
    bool loadConfig();
    bool saveConfig();

    QPlainTextEdit* editor() const { return m_editor; }
    QString detectionText() const;
    QString runtimeText() const;
    QString validationText() const;
    std::optional<integration::SlotRuntime> lastRuntime() const { return m_runtime; }
    bool isConfigLoaded() const { return m_loaded.has_value(); }

private:
    void askInstall();
    void askSave();
    void revalidate();
    void updateActions();
    void showRuntime(const integration::SlotRuntime& r);

    ui::InfoBar* m_detected;
    ui::Link* m_web;
    QPushButton* m_check;
    QPushButton* m_install;
    ui::MessageRow* m_runtimeState;
    QPushButton* m_load;
    QPushButton* m_save;
    QPlainTextEdit* m_editor;
    ui::MessageRow* m_validation;
    QLabel* m_saved;

    quint16 m_port = 0;
    QString m_version;
    std::optional<integration::SlotRuntime> m_runtime;
    std::optional<QString> m_loaded; // config.toml as loaded ("" = there was none)
    bool m_demo = false;
};

} // namespace fw::pages
