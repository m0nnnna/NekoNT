import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ApplicationWindow {
    id: win
    minimumWidth: 890; minimumHeight: 620
    width: 1060; height: 710; visible: true
    title: "NekoNT"
    color: "#171823"
    palette.window: "#171823"; palette.windowText: "#e8e8ef"; palette.button: "#262a36"
    palette.buttonText: "#e8e8ef"; palette.base: "#1c1f28"; palette.text: "#e8e8ef"
    palette.highlight: "#7063db"; palette.highlightedText: "#ffffff"
    palette.placeholderText: "#aeb3c9"

    RowLayout {
        anchors.fill: parent; spacing: 0
        Rectangle {
            Layout.fillHeight: true; Layout.preferredWidth: 190; color: "#10111b"
            ColumnLayout {
                anchors.fill: parent; anchors.margins: 12; spacing: 6
                RowLayout {
                    spacing: 10
                    Layout.margins: 10
                    Layout.bottomMargin: 28
                    Image { source: "qrc:/nekont.svg"; sourceSize.width: 36; sourceSize.height: 36 }
                    Label { text: "NekoNT"; font.pixelSize: 22; font.bold: true }
                }
                Repeater {
                    model: ["Library", "Add an app", "Diagnostics", "Settings", systemPackage ? "About" : "Install & update"]
                    delegate: Button {
                        id: nav
                        Layout.fillWidth: true
                        Layout.preferredHeight: 44
                        text: modelData
                        leftPadding: 16
                        highlighted: pages.currentIndex === index
                        onClicked: pages.currentIndex = index
                        background: Rectangle {
                            radius: 9
                            color: nav.highlighted ? "#36315e" : nav.hovered ? "#202232" : "transparent"
                            border.color: nav.visualFocus ? "#b2aaff" : "transparent"
                        }
                        contentItem: Label {
                            verticalAlignment: Text.AlignVCenter
                            text: nav.text
                            font.bold: nav.highlighted
                            color: nav.highlighted ? "#ddd9ff" : "#bcc1d5"
                        }
                    }
                }
                Item { Layout.fillHeight: true }
                Button { Layout.fillWidth: true; text: "Force quit all apps"; flat: true
                         palette.buttonText: "#e66"
                         onClicked: { killDialog.count = backend.nekontProcessCount(); killDialog.open() } }
                Label { text: "v" + Qt.application.version; color: "#a8aec5"; font.pixelSize: 11 }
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
                Loader {
                    sourceComponent: systemPackage ? about : updater
                    Component { id: updater; UpdatePage {} }
                    Component {
                        id: about
                        ColumnLayout {
                            spacing: 16
                            Image { Layout.alignment: Qt.AlignHCenter; source: "qrc:/nekont.svg"; sourceSize.width: 88; sourceSize.height: 88 }
                            Label { Layout.alignment: Qt.AlignHCenter; text: "NekoNT " + Qt.application.version; font.pixelSize: 26; font.bold: true }
                            Label { Layout.alignment: Qt.AlignHCenter; text: "Ubuntu package · amd64"; color: "#b7bcd1" }
                            Label { Layout.alignment: Qt.AlignHCenter; text: "To update, download the new .deb and install it with APT." }
                            Button {
                                Layout.alignment: Qt.AlignHCenter
                                text: "View releases"
                                onClicked: Qt.openUrlExternally("https://github.com/m0nnnna/NekoNT/releases")
                            }
                        }
                    }
                }
            }
            Rectangle {
                Layout.fillWidth: true; Layout.preferredHeight: 28; color: "#10111b"
                Label { anchors.fill: parent; anchors.leftMargin: 12; verticalAlignment: Text.AlignVCenter
                        text: backend.status; elide: Text.ElideRight; color: "#b7bcd1" }
            }
        }
    }

    Dialog {
        id: killDialog
        property int count: 0
        title: "Force quit all apps"; modal: true; anchors.centerIn: parent; width: 440
        standardButtons: Dialog.Cancel | Dialog.Ok
        Label { width: parent.width; wrapMode: Text.Wrap
                text: killDialog.count === 0 ? "No NekoNT processes are running. Clean up anything left behind anyway?"
                    : killDialog.count + " NekoNT process" + (killDialog.count === 1 ? "" : "es") + " will be killed at once, without letting the programs save: every app started from here or from a terminal, the GPU helper and the window viewer. Unsaved work in them is lost." }
        onAccepted: backend.killAll()
    }

    // an app or installer died instead of closing
    Dialog {
        id: failDialog
        property string appId; property string appName; property int code; property bool crashed; property int seconds; property string details
        title: appName + " didn't work"; modal: true; anchors.centerIn: parent; width: Math.min(win.width - 60, 640)
        function report() {
            return appName + (crashed ? " crashed" : " stopped with exit code " + code) + " after " + seconds + " s.\n\n"
                 + (details.length ? details : "(nothing in the log: verbose logging was off)") + "\n\nNekoNT " + Qt.application.version
        }
        ColumnLayout { width: parent.width; spacing: 10
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; font.pixelSize: 15
                    text: failDialog.crashed ? failDialog.appName + " crashed after " + failDialog.seconds + " s."
                        : failDialog.seconds < 5 ? failDialog.appName + " stopped right after starting (exit code " + failDialog.code + ")."
                        : failDialog.appName + " stopped with exit code " + failDialog.code + " after " + failDialog.seconds + " s." }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#b7bcd1"; font.pixelSize: 12
                    text: failDialog.details.length ? "What the log says:" : "The log has nothing useful: verbose logging is off. Run it again with verbose logging to see what happens." }
            ScrollView { Layout.fillWidth: true; Layout.preferredHeight: failDialog.details.length ? 160 : 0; visible: failDialog.details.length > 0
                TextArea { readOnly: true; text: failDialog.details; font.family: "monospace"; font.pixelSize: 11; wrapMode: TextArea.WrapAnywhere
                           background: Rectangle { color: "#10111b"; radius: 6 } } }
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
