import QtQuick
import org.kde.plasma.plasmoid
import PS3Xmb

WallpaperItem {
    id: root

    // Every screen shows the shared settings (XmbSettings). Plasma stores wallpaper settings per
    // screen, so a change applied in this screen's dialog is copied there for all screens; the
    // first screen to start seeds the shared settings from its own.
    property bool ready: false
    readonly property var configured: [root.configuration.Preset, root.configuration.Month, root.configuration.Hour,
                                       root.configuration.Glints, root.configuration.SceneAxis,
                                       root.configuration.Cursor, root.configuration.FrameRate,
                                       root.configuration.Sparkles, root.configuration.SparkleAmount,
                                       root.configuration.PauseCovered]
    function share() {
        XmbSettings.preset = root.configuration.Preset || "clock"
        XmbSettings.month = root.configuration.Month
        XmbSettings.hour = root.configuration.Hour
        XmbSettings.glints = root.configuration.Glints
        XmbSettings.sceneAxis = root.configuration.SceneAxis || "auto"
        XmbSettings.cursor = root.configuration.Cursor
        XmbSettings.frameRate = root.configuration.FrameRate
        XmbSettings.sparkles = root.configuration.Sparkles
        XmbSettings.sparkleAmount = root.configuration.SparkleAmount
        XmbSettings.pauseCovered = root.configuration.PauseCovered
    }
    onConfiguredChanged: if (ready) share()
    Component.onCompleted: {
        if (!XmbSettings.stored) share()
        ready = true
    }

    // A covered screen keeps its last frame; the simulation stops when every screen is covered.
    Loader { id: cover; anchors.fill: parent; active: XmbSettings.pauseCovered; source: "Covered.qml" }

    XmbBackground {
        anchors.fill: parent
        preset: XmbSettings.preset
        month: XmbSettings.month
        hour: XmbSettings.hour
        glints: XmbSettings.glints
        sceneAxis: XmbSettings.sceneAxis
        cursor: XmbSettings.cursor
        frameRate: XmbSettings.frameRate
        sparkles: XmbSettings.sparkles / 100
        sparkleAmount: XmbSettings.sparkleAmount / 100
        running: !(cover.item && cover.item.covered)
    }
}
