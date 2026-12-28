import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    Dialog {
        id: resetDialog
        anchors.centerIn: parent
        width: 440
        modal: true
        title: "Reset Windows environment?"
        standardButtons: Dialog.Cancel | Dialog.Ok
        Label { width: parent.width; wrapMode: Text.Wrap; text: "This permanently deletes installed programs and all files and saves on the virtual C drive. Close all apps and back up your files first." }
        onAccepted: backend.resetPrefix()
    }
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 8
        Label { text: "Settings"; font.pixelSize: 26; font.bold: true }
        component Opt: CheckBox { property string key; checked: backend.settings[key]; onToggled: backend.setSetting(key, checked) }
        Opt { key: "gpu"; text: "GPU acceleration (Vulkan) for new apps" }
        Opt { visible: backend.dxvkAvailable(); key: "dxvk"; text: "Force DXVK for all programs, including launchers" }
        Opt { key: "audio"; text: "Sound" }
        Opt { key: "seamless"; text: "Seamless windows (each app window separate)" }
        Opt { key: "relmouse"; text: "Capture mouse for games" }
        Opt { key: "debug"; text: "Verbose logging (slower)" }
        RowLayout { spacing: 12
            Opt { key: "hostDrives"; text: "Show Linux files and mounted drives" }
            Button { text: "Edit drive letters…"; onClicked: backend.openDrives() } }
        Label { text: "Extra environment (advanced, NT_* only, one KEY=VALUE per line)"; color: "#b7bcd1" }
        ScrollView { Layout.fillWidth: true; Layout.preferredHeight: 90
            TextArea { text: backend.settings.extraEnv; onEditingFinished: backend.setSetting("extraEnv", text)
                       background: Rectangle { color: "#0f1116"; radius: 6 } } }
        Item { Layout.fillHeight: true }
        Button { text: "Reset Windows environment (removes installed programs)"; onClicked: resetDialog.open() }
    }
}
