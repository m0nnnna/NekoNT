import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: library
    component PrimaryButton: Button {
        id: actionButton
        highlighted: true
        background: Rectangle {
            implicitWidth: 104
            implicitHeight: 38
            radius: 8
            color: actionButton.down ? "#493db3" : actionButton.hovered ? "#7668e8" : "#6153ce"
            border.color: actionButton.visualFocus ? "white" : "transparent"
        }
        contentItem: Label {
            text: actionButton.text
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            font.bold: true
            color: "white"
        }
    }
    property string expandedId: ""
    signal addRequested()
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 12
        RowLayout {
            Label { text: "Library"; font.pixelSize: 26; font.bold: true; Layout.fillWidth: true }
            TextField {
                id: search
                visible: backend.apps.length > 0
                placeholderText: "Search apps"
                placeholderTextColor: "#aeb3c9"
                leftPadding: 12
                background: Rectangle {
                    implicitHeight: 38
                    implicitWidth: 200
                    color: "#202232"
                    radius: 8
                    border.color: search.activeFocus ? "#998eff" : "#3a3e55"
                }
                onVisibleChanged: if (!visible) clear()
            }
            PrimaryButton { visible: backend.apps.length > 0; text: "+  Add app"; highlighted: true; onClicked: library.addRequested() }
        }
        ColumnLayout {
            visible: backend.apps.length === 0
            Layout.alignment: Qt.AlignCenter
            spacing: 14
            Image { Layout.alignment: Qt.AlignHCenter; source: "qrc:/nekont.svg"; sourceSize.width: 84; sourceSize.height: 84 }
            Label { Layout.alignment: Qt.AlignHCenter; text: "Add your first Windows app"; font.bold: true; font.pixelSize: 21 }
            Label { Layout.alignment: Qt.AlignHCenter; color: "#b7bcd1"; text: "Choose a setup file, a portable .exe or a built-in app." }
            PrimaryButton { Layout.alignment: Qt.AlignHCenter; text: "+  Add app"; highlighted: true; onClicked: library.addRequested() }
        }
        Label { visible: backend.apps.length > 0 && !apps.count; text: "No matching apps"; color: "#b7bcd1" }
        ListView {
            id: apps
            visible: backend.apps.length > 0
            Layout.fillWidth: true; Layout.fillHeight: true; clip: true; spacing: 10
            ScrollBar.vertical: ScrollBar {}
            model: backend.apps.filter(app => app.name.toLowerCase().includes(search.text.trim().toLowerCase()))
            delegate: Rectangle {
                id: row
                width: ListView.view.width; height: col.implicitHeight + 24; radius: 8; color: "#222435"
                property bool running: { backend.apps; return backend.isRunning(modelData.id) }
                property bool gpuOn: modelData.gpu === undefined ? backend.settings.gpu : modelData.gpu
                // programs the direct driver should run: a launcher starts the game, so it names the game's program
                function directHint() { return modelData.exe.toLowerCase().indexOf("battle.net") >= 0 ? "Wow.exe" : modelData.exe.split("\\").pop() }
                ColumnLayout {
                    id: col
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 12; spacing: 6
                    RowLayout {
                        Layout.fillWidth: true; spacing: 12
                        Rectangle { Layout.preferredWidth: 40; Layout.preferredHeight: 40; radius: 8; color: "#514987"
                            Label { anchors.centerIn: parent; text: modelData.name.charAt(0).toUpperCase(); font.pixelSize: 20; font.bold: true } }
                        ColumnLayout { Layout.fillWidth: true; spacing: 0
                            Label { Layout.fillWidth: true; elide: Text.ElideRight; text: modelData.name; font.pixelSize: 16 }
                            Label { text: modelData.exe; color: "#a8aec5"; font.pixelSize: 11; elide: Text.ElideMiddle; Layout.fillWidth: true } }
                        PrimaryButton { text: row.running ? "Stop" : "Launch"; highlighted: !row.running
                                 onClicked: row.running ? backend.stop(modelData.id) : backend.launch(modelData.id) }
                        Button { id: options; text: "Options"; checked: library.expandedId === modelData.id; onClicked: library.expandedId = checked ? "" : modelData.id }
                    }
                    RowLayout {
                        visible: options.checked
                        CheckBox { text: "GPU"; checked: row.gpuOn
                                   onToggled: backend.setAppOption(modelData.id, "gpu", checked) }
                        CheckBox { visible: backend.dxvkAvailable(); text: "DXVK"; enabled: row.gpuOn
                                   checked: modelData.dxvk === undefined ? backend.settings.dxvk : modelData.dxvk
                                   onToggled: backend.setAppOption(modelData.id, "dxvk", checked)
                                   ToolTip.visible: hovered; ToolTip.text: "Direct3D through DXVK / vkd3d-proton. Games a launcher starts get it automatically; turn it on for a program you start directly." }
                        CheckBox { text: "Direct"; enabled: row.gpuOn; checked: modelData.direct === true
                                   onToggled: { backend.setAppOption(modelData.id, "direct", checked)
                                                if (checked && !modelData.directExes) backend.setAppOption(modelData.id, "directExes", row.directHint()) }
                                   ToolTip.visible: hovered; ToolTip.text: backend.directAvailable()
                                       ? "Direct Vulkan driver (64-bit programs): fewer calls cost, and ray tracing support that some games need (World of Warcraft's newer shaders)."
                                       : "ntlayer-direct is not installed next to the manager, so this has no effect." }
                        Item { Layout.fillWidth: true }
                        Button { text: "Remove"; flat: true; enabled: !row.running; onClicked: backend.removeApp(modelData.id) }
                    }
                    RowLayout {
                        visible: options.checked && modelData.direct === true && row.gpuOn; Layout.fillWidth: true; spacing: 8
                        Label { text: "Run these programs in the direct driver:"; color: "#b7bcd1"; font.pixelSize: 12 }
                        TextField { Layout.fillWidth: true; text: modelData.directExes ? modelData.directExes : ""; placeholderText: row.directHint()
                                    onEditingFinished: backend.setAppOption(modelData.id, "directExes", text) }
                        Label { visible: !backend.directAvailable(); text: "ntlayer-direct missing"; color: "#e66"; font.pixelSize: 12 }
                    }
                }
            }
        }
    }
}
