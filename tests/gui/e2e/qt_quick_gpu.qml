import QtQuick
import QtQuick.Controls

ApplicationWindow {
    id: window
    visible: true
    width: 960
    height: 540
    minimumWidth: width
    maximumWidth: width
    minimumHeight: height
    maximumHeight: height
    title: "VMIA Qt Quick GPU Benchmark"
    color: "#162232"

    property real phase: 0
    property bool autoFinish: true

    NumberAnimation on phase {
        from: 0
        to: Math.PI * 2
        duration: 3500
        loops: Animation.Infinite
    }

    Repeater {
        model: 360
        delegate: Rectangle {
            required property int index
            readonly property real angle: window.phase + index * 0.31
            width: 48 + (index % 5) * 13
            height: width
            radius: width / 5
            color: Qt.hsla((index % 32) / 32, 0.65, 0.57, 0.61)
            rotation: Math.sin(angle * 2) * 150
            x: ((index * 53) % 880) + 36 * Math.cos(angle)
            y: ((index * 37) % 495) + 34 * Math.sin(angle)
            antialiasing: true
        }
    }

    Timer {
        interval: 3500
        running: window.autoFinish
        onTriggered: {
            console.log("vmia-bench-start")
            sample.start()
        }
    }

    Timer {
        id: sample
        interval: 10000
        onTriggered: {
            console.log("vmia-bench-end")
            // Leave the process tree available for the host's final CPU sample.
            finish.start()
        }
    }

    Timer {
        id: finish
        interval: 1500
        onTriggered: Qt.quit()
    }
}
