import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 8
        Label { text: "Settings"; font.pixelSize: 22 }
        component Opt: CheckBox { property string key; checked: backend.settings[key]; onToggled: backend.setSetting(key, checked) }
        Opt { key: "gpu"; text: "GPU acceleration (Vulkan) for new apps" }
        Opt { key: "dxvk"; text: "Force DXVK for every program, including launchers (leave off: games get it automatically)" }
        Opt { key: "audio"; text: "Sound" }
        Opt { key: "seamless"; text: "Seamless windows (each app window separate)" }
        Opt { key: "relmouse"; text: "Capture mouse for games" }
        Opt { key: "debug"; text: "Verbose logging (slower)" }
        RowLayout { spacing: 12
            Opt { key: "hostDrives"; text: "Show host drives (Z: = /, E: and up = disks and network shares)" }
            Button { text: "Edit drive letters…"; onClicked: backend.openDrives() } }
        Label { text: "Extra environment (advanced, NT_* only, one KEY=VALUE per line)"; color: "#aab" }
        ScrollView { Layout.fillWidth: true; Layout.preferredHeight: 90
            TextArea { text: backend.settings.extraEnv; onEditingFinished: backend.setSetting("extraEnv", text)
                       background: Rectangle { color: "#0f1116"; radius: 6 } } }
        Item { Layout.fillHeight: true }
        Button { text: "Reset Windows environment (removes installed programs)"; onClicked: backend.resetPrefix() }
    }
}
