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
                    model: ["Library", "Add / Install", "Diagnostics", "Settings"]
                    delegate: Button {
                        Layout.fillWidth: true; text: modelData; flat: true
                        highlighted: pages.currentIndex === index
                        onClicked: pages.currentIndex = index
                    }
                }
                Item { Layout.fillHeight: true }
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
            }
            Rectangle {
                Layout.fillWidth: true; Layout.preferredHeight: 28; color: "#0f1116"
                Label { anchors.fill: parent; anchors.leftMargin: 12; verticalAlignment: Text.AlignVCenter
                        text: backend.status; elide: Text.ElideRight; color: "#aab" }
            }
        }
    }
}
