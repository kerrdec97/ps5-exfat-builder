#pragma once

// The games found below a chosen folder ("D:\Games"), one row each with "Use
// this game": Build image and One Shot show it instead of an error. Build
// image also leads to the Library, which builds many games in one go.

#include <QWidget>

#include <functional>

class QVBoxLayout;

namespace fw::ui {
struct GameSummary;
}

namespace fw::pages {

class GameRootsBox : public QWidget {
public:
    explicit GameRootsBox(QWidget* parent = nullptr); // hidden until it has games
    // The first eight of s.gameRoots, and how many more there are.
    void setGames(const ui::GameSummary& s);
    std::function<void(const QString& root)> onChosen;
    std::function<void(const QString& folder)> onAllOfThem; // set: a link offers it, for the whole folder

private:
    QVBoxLayout* m_list;
};

} // namespace fw::pages
