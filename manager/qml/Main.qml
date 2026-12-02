import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 960; height: 640; visible: true
    title: "nekoNT"
    color: "#14161c"
    palette.window: "#14161c"; palette.windowText: "#e8e8ef"; palette.button: "#262a36"
    palette.buttonText: "#e8e8ef"; palette.base: "#1c1f28"; palette.text: "#e8e8ef"
    palette.highlight: "#e0559a"; palette.highlightedText: "#ffffff"

    RowLayout {
        anchors.fill: parent; spacing: 0
        Rectangle {
            Layout.fillHeight: true; Layout.preferredWidth: 190; color: "#0f1116"
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 12; spacing: 6
                Label { text: "nekoNT"; font.pixelSize: 24; font.bold: true; color: "#e0559a"; Layout.bottomMargin: 14 }
                Repeater {
                    model: ["Library", "Add / Install", "Diagnostics", "Settings", "Install / Update"]
                    delegate: Button {
                        Layout.fillWidth: true; text: modelData; flat: true
                        highlighted: pages.currentIndex === index
                        onClicked: pages.currentIndex = index
                    }
                }
                Item { Layout.fillHeight: true }
                Button { Layout.fillWidth: true; text: "Kill all nekoNT"; flat: true
                         palette.buttonText: "#e66"
                         onClicked: { killDialog.count = backend.nekontProcessCount(); killDialog.open() } }
                Label { text: "v" + Qt.application.version; color: "#777"; font.pixelSize: 11 }
            }
        }
        ColumnLayout {
            Layout.fillWidth: true; Layout.fillHeight: true; spacing: 0
            StackLayout {
                id: pages; Layout.fillWidth: true; Layout.fillHeight: true
                LibraryPage { onAddRequested: pages.currentIndex = 1 }
                AddPage { onDone: pages.currentIndex = 0 }
                DiagnosticsPage {}
                SettingsPage {}
                UpdatePage {}
            }
            Rectangle {
                Layout.fillWidth: true; Layout.preferredHeight: 28; color: "#0f1116"
                Label { anchors.fill: parent; anchors.leftMargin: 12; verticalAlignment: Text.AlignVCenter
                        text: backend.status; elide: Text.ElideRight; color: "#aab" }
            }
        }
    }

    Dialog {
        id: killDialog
        property int count: 0
        title: "Kill all nekoNT"; modal: true; anchors.centerIn: parent; width: 440
        standardButtons: Dialog.Cancel | Dialog.Ok
        Label { width: parent.width; wrapMode: Text.Wrap
                text: killDialog.count === 0 ? "No nekoNT processes are running. Clean up anything left behind anyway?"
                    : killDialog.count + " nekoNT process" + (killDialog.count === 1 ? "" : "es") + " will be killed at once, without letting the programs save: every app started from here or from a terminal, the GPU helper and the window viewer. Unsaved work in them is lost." }
        onAccepted: backend.killAll()
    }

    // an app or installer died instead of closing
    Dialog {
        id: failDialog
        property string appId; property string appName; property int code; property bool crashed; property int seconds; property string details
        title: appName + " didn't work"; modal: true; anchors.centerIn: parent; width: Math.min(win.width - 60, 640)
        function report() {
            return appName + (crashed ? " crashed" : " stopped with exit code " + code) + " after " + seconds + " s.\n\n"
                 + (details.length ? details : "(nothing in the log: verbose logging was off)") + "\n\nnekoNT " + Qt.application.version
        }
        ColumnLayout { width: parent.width; spacing: 10
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; font.pixelSize: 15
                    text: failDialog.crashed ? failDialog.appName + " crashed after " + failDialog.seconds + " s."
                        : failDialog.seconds < 5 ? failDialog.appName + " stopped right after starting (exit code " + failDialog.code + ")."
                        : failDialog.appName + " stopped with exit code " + failDialog.code + " after " + failDialog.seconds + " s." }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#aab"; font.pixelSize: 12
                    text: failDialog.details.length ? "What the log says:" : "The log has nothing useful: verbose logging is off. Run it again with verbose logging to see what happens." }
            ScrollView { Layout.fillWidth: true; Layout.preferredHeight: failDialog.details.length ? 160 : 0; visible: failDialog.details.length > 0
                TextArea { readOnly: true; text: failDialog.details; font.family: "monospace"; font.pixelSize: 11; wrapMode: TextArea.WrapAnywhere
                           background: Rectangle { color: "#0f1116"; radius: 6 } } }
            RowLayout { spacing: 8
                Button { text: "Run again with verbose logging"; highlighted: true; visible: failDialog.appId !== "installer"
                         onClicked: { failDialog.close(); backend.launchVerbose(failDialog.appId) } }
                Button { text: "Copy details"; onClicked: backend.copyText(failDialog.report()) }
                Button { text: "Open logs folder"; onClicked: backend.openLogs() }
                Item { Layout.fillWidth: true }
                Button { text: "Close"; onClicked: failDialog.close() }
            }
        }
    }
    Connections {
        target: backend
        function onAppFailed(id, name, code, crashed, seconds, details) {
            failDialog.appId = id; failDialog.appName = name; failDialog.code = code; failDialog.crashed = crashed
            failDialog.seconds = seconds; failDialog.details = details; failDialog.open()
        }
    }
}
