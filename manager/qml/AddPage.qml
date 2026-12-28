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
    FileDialog { id: setupDlg; nameFilters: ["Windows programs (*.exe *.EXE)"]; onAccepted: { root.found = []; backend.installExe(backend.localPath(selectedFile)) } }
    FileDialog { id: runDlg; nameFilters: ["Windows programs (*.exe *.EXE)"]; onAccepted: { backend.addPortable(backend.localPath(selectedFile), ""); root.done() } }

    ScrollView {
        id: scroll
        anchors.fill: parent; anchors.margins: 20; contentWidth: availableWidth
        ColumnLayout {
            id: form; width: scroll.availableWidth; spacing: 12
            Label { text: "Add an app"; font.pixelSize: 26; font.bold: true }
            RowLayout { visible: root.drives.length > 0
                Label { text: "File picker starts in:"; color: "#b7bcd1" }
                ComboBox { id: driveBox; Layout.preferredWidth: 360; textRole: "name"
                    model: [{name: "Default location", url: "file:///"}].concat(root.drives)
                    onActivated: (i) => root.startDir = i === 0 ? "file:///" : root.drives[i-1].url }
                Button { text: "Refresh"; onClicked: root.refreshDrives() } }

            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#a8aec5"; font.pixelSize: 11
                    text: "To use a network share, connect to it on the desktop first, then press Refresh." }

            Label { text: "Install a Windows program"; font.pixelSize: 16 }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#b7bcd1"
                    text: "Choose a trusted setup .exe. When setup finishes, select a program to add to your library." }
            Button { highlighted: true; text: backend.busy ? "Installer running..." : "Choose setup file..."; enabled: !backend.busy; onClicked: root.openDlg(setupDlg) }
            Repeater {
                model: root.found
                delegate: RowLayout { Layout.fillWidth: true
                    Label { text: modelData; Layout.fillWidth: true; elide: Text.ElideMiddle }
                    Button { text: "Add to library"; onClicked: { backend.addInstalled(modelData, ""); root.done() } } }
            }
            Label { visible: root.found.length === 0 && !backend.busy; text: ""; }

            Rectangle { Layout.fillWidth: true; height: 1; color: "#333" }
            Label { text: "Run a program without installing"; font.pixelSize: 16 }
            Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#b7bcd1"
                    text: "For portable apps and games. Its folder is shown to the program as drive D:." }
            Button { text: "Choose .exe..."; onClicked: root.openDlg(runDlg) }

            Rectangle { Layout.fillWidth: true; height: 1; color: "#333" }
            Label { text: "Built-in apps"; font.pixelSize: 16 }
            Repeater {
                model: backend.catalog
                delegate: RowLayout { Layout.fillWidth: true
                    ColumnLayout { Layout.fillWidth: true; spacing: 0
                        Label { text: modelData.name } Label { text: modelData.blurb; color: "#a8aec5"; font.pixelSize: 11 } }
                    Button { text: "Add"; onClicked: { backend.addInstalled(modelData.exe, modelData.name); root.done() } } }
            }
        }
    }
}
