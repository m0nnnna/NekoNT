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
                id: row
                width: ListView.view.width; height: col.implicitHeight + 24; radius: 8; color: "#1c1f28"
                property bool running: { backend.apps; return backend.isRunning(modelData.id) }
                property bool gpuOn: modelData.gpu === undefined ? backend.settings.gpu : modelData.gpu
                // programs the direct driver should run: a launcher starts the game, so it names the game's program
                function directHint() { return modelData.exe.toLowerCase().indexOf("battle.net") >= 0 ? "Wow.exe" : modelData.exe.split("\\").pop() }
                ColumnLayout {
                    id: col
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 12; spacing: 6
                    RowLayout {
                        Layout.fillWidth: true; spacing: 12
                        Rectangle { Layout.preferredWidth: 40; Layout.preferredHeight: 40; radius: 8; color: "#e0559a"
                            Label { anchors.centerIn: parent; text: modelData.name.charAt(0).toUpperCase(); font.pixelSize: 20; font.bold: true } }
                        ColumnLayout { Layout.fillWidth: true; spacing: 0
                            Label { text: modelData.name; font.pixelSize: 16 }
                            Label { text: modelData.exe; color: "#889"; font.pixelSize: 11; elide: Text.ElideMiddle; Layout.fillWidth: true } }
                        CheckBox { text: "GPU"; checked: row.gpuOn
                                   onToggled: backend.setAppOption(modelData.id, "gpu", checked) }
                        CheckBox { text: "DXVK"; enabled: row.gpuOn
                                   checked: modelData.dxvk === undefined ? backend.settings.dxvk : modelData.dxvk
                                   onToggled: backend.setAppOption(modelData.id, "dxvk", checked)
                                   ToolTip.visible: hovered; ToolTip.text: "Direct3D through DXVK / vkd3d-proton. Games a launcher starts get it automatically; turn it on for a program you start directly." }
                        CheckBox { text: "Direct"; enabled: row.gpuOn; checked: modelData.direct === true
                                   onToggled: { backend.setAppOption(modelData.id, "direct", checked)
                                                if (checked && !modelData.directExes) backend.setAppOption(modelData.id, "directExes", row.directHint()) }
                                   ToolTip.visible: hovered; ToolTip.text: backend.directAvailable()
                                       ? "Direct Vulkan driver (64-bit programs): fewer calls cost, and ray tracing support that some games need (World of Warcraft's newer shaders)."
                                       : "ntlayer-direct is not installed next to the manager, so this has no effect." }
                        Button { text: running ? "Stop" : "Play"; highlighted: !running
                                 onClicked: running ? backend.stop(modelData.id) : backend.launch(modelData.id) }
                        Button { text: "Remove"; flat: true; enabled: !running; onClicked: backend.removeApp(modelData.id) }
                    }
                    RowLayout {
                        visible: modelData.direct === true && row.gpuOn; Layout.fillWidth: true; spacing: 8
                        Label { text: "Run these programs in the direct driver:"; color: "#aab"; font.pixelSize: 12 }
                        TextField { Layout.fillWidth: true; text: modelData.directExes ? modelData.directExes : ""; placeholderText: row.directHint()
                                    onEditingFinished: backend.setAppOption(modelData.id, "directExes", text) }
                        Label { visible: !backend.directAvailable(); text: "ntlayer-direct missing"; color: "#e66"; font.pixelSize: 12 }
                    }
                }
            }
        }
    }
}
