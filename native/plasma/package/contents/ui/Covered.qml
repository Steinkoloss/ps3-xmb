// SPDX-License-Identifier: GPL-2.0-or-later
// Whether a maximized or fullscreen window hides this screen's desktop (current virtual desktop
// and activity). Loaded separately, so the wallpaper still runs where the module is missing.
import QtQuick
import QtQuick.Window
import org.kde.kwindowsystem
import org.kde.taskmanager as TaskManager

Item {
    id: root
    // Covered for a second: window animations have finished and nothing moves behind them.
    // Uncovering (including Peek at Desktop / Meta+D) takes effect at once.
    property bool covered: false
    property bool hidden: false
    readonly property bool showingDesktop: KWindowSystem.showingDesktop
    onHiddenChanged: if (!hidden) { settle.stop(); covered = false } else settle.restart()
    onShowingDesktopChanged: if (showingDesktop) { settle.stop(); hidden = false; covered = false } else look.start()

    Timer { id: settle; interval: 1000; onTriggered: root.covered = root.hidden }
    // One look per burst of model changes.
    Timer { id: look; interval: 0; onTriggered: root.hidden = root.find() }

    function find() {
        if (KWindowSystem.showingDesktop) return false
        for (let row = 0; row < tasks.count; ++row) {
            const index = tasks.index(row, 0)
            const is = role => tasks.data(index, role) === true
            if (is(TaskManager.AbstractTasksModel.IsWindow) && !is(TaskManager.AbstractTasksModel.IsMinimized) &&
                !is(TaskManager.AbstractTasksModel.IsHidden) &&
                (is(TaskManager.AbstractTasksModel.IsFullScreen) || is(TaskManager.AbstractTasksModel.IsMaximized))) return true
        }
        return false
    }

    TaskManager.VirtualDesktopInfo { id: desktops }
    TaskManager.ActivityInfo { id: activities }
    TaskManager.TasksModel {
        id: tasks
        groupMode: TaskManager.TasksModel.GroupDisabled
        screenGeometry: Qt.rect(root.Screen.virtualX, root.Screen.virtualY, root.Screen.width, root.Screen.height)
        virtualDesktop: desktops.currentDesktop
        activity: activities.currentActivity
        filterByScreen: true
        filterByVirtualDesktop: true
        filterByActivity: true
        onDataChanged: look.start()
        onRowsInserted: look.start()
        onRowsRemoved: look.start()
        onModelReset: look.start()
        onLayoutChanged: look.start()
    }
    Component.onCompleted: look.start()
}
