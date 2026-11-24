import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    signal addRequested()
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 12
        RowLayout {
            Label { text: "Your apps"; font.pixelSize: 22; Layout.fillWidth: true }
            Button { text: "Add app"; highlighted: true; onClicked: addRequested() }
        }
        Label {
            visible: backend.apps.length === 0; Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#aab"
            text: "Nothing here yet. Use Add / Install to install a Windows setup file, run a program directly, or pick from the catalog."
        }
        ListView {
            Layout.fillWidth: true; Layout.fillHeight: true; clip: true; spacing: 8
            model: backend.apps
            delegate: Rectangle {
                width: ListView.view.width; height: 64; radius: 8; color: "#1c1f28"
                property bool running: { backend.apps; return backend.isRunning(modelData.id) }
                RowLayout {
                    anchors.fill: parent; anchors.margins: 12; spacing: 12
                    Rectangle { Layout.preferredWidth: 40; Layout.preferredHeight: 40; radius: 8; color: "#e0559a"
                        Label { anchors.centerIn: parent; text: modelData.name.charAt(0).toUpperCase(); font.pixelSize: 20; font.bold: true } }
                    ColumnLayout { Layout.fillWidth: true; spacing: 0
                        Label { text: modelData.name; font.pixelSize: 16 }
                        Label { text: modelData.exe; color: "#889"; font.pixelSize: 11; elide: Text.ElideMiddle; Layout.fillWidth: true } }
                    CheckBox { text: "GPU"; checked: modelData.gpu === undefined ? backend.settings.gpu : modelData.gpu
                               onToggled: backend.setAppOption(modelData.id, "gpu", checked) }
                    Button { text: running ? "Stop" : "Play"; highlighted: !running
                             onClicked: running ? backend.stop(modelData.id) : backend.launch(modelData.id) }
                    Button { text: "Remove"; flat: true; enabled: !running; onClicked: backend.removeApp(modelData.id) }
                }
            }
        }
    }
}
