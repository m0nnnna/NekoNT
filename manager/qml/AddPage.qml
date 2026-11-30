import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs

Item {
    id: root
    signal done()
    property var found: []
    Connections { target: backend; function onInstallFinished(l) { root.found = l } }

    property var drives: backend.mountedDrives()
    onVisibleChanged: if (visible) refreshDrives()
    function refreshDrives() { drives = backend.mountedDrives(); startDir = "file:///"; driveBox.currentIndex = 0 }
    property url startDir: "file:///"
    function openDlg(d) { if (startDir.toString() !== "file:///") d.currentFolder = startDir; d.open() }
    FileDialog { id: setupDlg; nameFilters: ["Windows programs (*.exe)"]; onAccepted: backend.installExe(backend.localPath(selectedFile)) }
    FileDialog { id: runDlg; nameFilters: ["Windows programs (*.exe)"]; onAccepted: backend.addPortable(backend.localPath(selectedFile), "") }

    ScrollView {
        anchors.fill: parent; anchors.margins: 20; contentWidth: availableWidth
        ColumnLayout {
            width: parent.width; spacing: 14
            Label { text: "Add an app"; font.pixelSize: 22 }
            RowLayout { visible: root.drives.length > 0
                Label { text: "File picker starts in:"; color: "#aab" }
                ComboBox { id: driveBox; Layout.preferredWidth: 360; textRole: "name"
                    model: [{name: "Default location", url: "file:///"}].concat(root.drives)
                    onActivated: (i) => root.startDir = i === 0 ? "file:///" : root.drives[i-1].url }
                Button { text: "Refresh"; onClicked: root.refreshDrives() } }

            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#889"; font.pixelSize: 11
                    text: "To use a network share, connect to it on the desktop first, then press Refresh." }

            Label { text: "Install a Windows program"; font.pixelSize: 16 }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#aab"
                    text: "Pick the downloaded setup .exe. It runs inside nekoNT's Windows environment; when it finishes you choose which program to add." }
            Button { text: backend.busy ? "Installer running..." : "Choose setup file..."; enabled: !backend.busy; onClicked: root.openDlg(setupDlg) }
            Repeater {
                model: root.found
                delegate: RowLayout { Layout.fillWidth: true
                    Label { text: modelData; Layout.fillWidth: true; elide: Text.ElideMiddle }
                    Button { text: "Add to library"; onClicked: { backend.addInstalled(modelData, ""); root.done() } } }
            }
            Label { visible: root.found.length === 0 && !backend.busy; text: ""; }

            Rectangle { Layout.fillWidth: true; height: 1; color: "#333" }
            Label { text: "Run a program without installing"; font.pixelSize: 16 }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#aab"
                    text: "For portable apps and games. Its folder is shown to the program as drive D:." }
            Button { text: "Choose .exe..."; onClicked: root.openDlg(runDlg) }

            Rectangle { Layout.fillWidth: true; height: 1; color: "#333" }
            Label { text: "Catalog"; font.pixelSize: 16 }
            Repeater {
                model: backend.catalog
                delegate: RowLayout { Layout.fillWidth: true
                    ColumnLayout { Layout.fillWidth: true; spacing: 0
                        Label { text: modelData.name } Label { text: modelData.blurb; color: "#889"; font.pixelSize: 11 } }
                    Label { text: modelData.status; color: modelData.status === "works" ? "#6c6" : "#ca5" }
                    Button { text: "Add"; onClicked: { backend.addInstalled(modelData.exe, modelData.name); root.done() } } }
            }
        }
    }
}
