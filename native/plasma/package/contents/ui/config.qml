import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import PS3Xmb

Kirigami.FormLayout {
    id: root
    twinFormLayouts: parentLayout

    property string cfg_Preset
    property int cfg_Month
    property string cfg_SceneAxis
    property alias cfg_Cursor: cursor.checked
    property alias cfg_Hour: hour.value
    property alias cfg_Glints: glints.checked
    property alias cfg_FrameRate: frameRate.value
    property alias cfg_SparkleAmount: sparkleAmount.value
    property alias cfg_Sparkles: sparkles.value
    property alias cfg_PauseCovered: pauseCovered.checked
    property alias formLayout: root

    // Show the settings every screen shares (XmbSettings), not this screen's stored copy.
    Component.onCompleted: {
        if (!XmbSettings.stored) return
        cfg_Preset = XmbSettings.preset
        cfg_Month = XmbSettings.month
        cfg_Hour = XmbSettings.hour
        cfg_Glints = XmbSettings.glints
        cfg_SceneAxis = XmbSettings.sceneAxis
        cfg_Cursor = XmbSettings.cursor
        cfg_FrameRate = XmbSettings.frameRate
        cfg_Sparkles = XmbSettings.sparkles
        cfg_SparkleAmount = XmbSettings.sparkleAmount
        cfg_PauseCovered = XmbSettings.pauseCovered
    }

    QQC2.ComboBox {
        Kirigami.FormData.label: "Scene set:"
        readonly property var values: ["clock", "day", "night", "yoake", "higure"]
        model: ["Follow the clock (console)", "Day", "Night", "Dawn (yoake)", "Dusk (higure)"]
        currentIndex: Math.max(0, values.indexOf(root.cfg_Preset))
        onActivated: index => root.cfg_Preset = values[index]
    }
    QQC2.ComboBox {
        Kirigami.FormData.label: "Month colour:"
        // QML Locale month names are 0-based (JS dates); index 0 follows the calendar.
        model: ["Follow calendar"].concat(Array.from({length: 12}, (_, i) => Qt.locale().standaloneMonthName(i)))
        currentIndex: Math.max(0, Math.min(12, root.cfg_Month))
        onActivated: index => root.cfg_Month = index
    }
    QQC2.ComboBox {
        Kirigami.FormData.label: "Across screens:"
        readonly property var values: ["auto", "level", "exact"]
        model: ["Automatic", "Always level", "Exact angle"]
        currentIndex: Math.max(0, values.indexOf(root.cfg_SceneAxis))
        onActivated: index => root.cfg_SceneAxis = values[index]
        QQC2.ToolTip.visible: hovered
        QQC2.ToolTip.text: ["The weave follows the line between your screens, snapped level or upright when it is within 20°.",
                            "The weave is always horizontal.",
                            "The weave follows the line between your screen centres exactly, even a slight tilt."][currentIndex]
    }
    QQC2.CheckBox {
        id: cursor
        Kirigami.FormData.label: "Cursor:"
        text: "Moves the sparkles (not on the real console)"
    }
    QQC2.CheckBox {
        id: pauseCovered
        Kirigami.FormData.label: "Pause:"
        text: "While a maximized or fullscreen window covers the screen"
    }
    RowLayout {
        Kirigami.FormData.label: "Frame rate:"
        QQC2.Slider {
            id: frameRate
            from: 10; to: 60; stepSize: 1
            snapMode: QQC2.Slider.SnapAlways
            Layout.preferredWidth: Kirigami.Units.gridUnit * 12
        }
        QQC2.Label { text: frameRate.value + " fps" }
    }
    RowLayout {
        Kirigami.FormData.label: "Sparkles:"
        QQC2.Slider {
            id: sparkleAmount
            from: 0; to: 200; stepSize: 5
            snapMode: QQC2.Slider.SnapAlways
            Layout.preferredWidth: Kirigami.Units.gridUnit * 12
        }
        QQC2.Label { text: sparkleAmount.value ? sparkleAmount.value + "%" : "off" }
    }
    RowLayout {
        Kirigami.FormData.label: "Sparkle intensity:"
        QQC2.Slider {
            id: sparkles
            from: 0; to: 200; stepSize: 5
            snapMode: QQC2.Slider.SnapAlways
            Layout.preferredWidth: Kirigami.Units.gridUnit * 12
        }
        QQC2.Label { text: sparkles.value ? sparkles.value + "%" : "off" }
    }
    QQC2.CheckBox {
        id: glints
        Kirigami.FormData.label: "Glints:"
        text: "Faint glow around the sparkles"
    }
    QQC2.SpinBox {
        id: hour
        Kirigami.FormData.label: "Time of day:"
        from: -1; to: 23
        textFromValue: value => value < 0 ? "Follow clock" : value + ":00"
    }
}
