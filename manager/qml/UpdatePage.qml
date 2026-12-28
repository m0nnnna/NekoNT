import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    property var inst: backend.install
    property var upd: backend.update
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 10
        Label { text: "Install and update"; font.pixelSize: 26; font.bold: true }
        Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#b7bcd1"
                text: "This manager is NekoNT " + inst.version + ", running from " + inst.runningFrom + "." }
        Rectangle { Layout.fillWidth: true; height: 1; color: "#262a36" }

        // install
        Label { text: "Install"; font.pixelSize: 16 }
        Label { Layout.fillWidth: true; wrapMode: Text.Wrap
                text: inst.runningInstalled ? "Installed at " + inst.installRoot + ". The nekont command and the menu entry point there."
                    : inst.installed ? "A copy is installed at " + inst.installRoot + ", but this manager is running from somewhere else."
                    : "NekoNT is not installed: this manager is running from an unpacked package. Installing copies it to " + inst.installRoot + " and adds the nekont command and a menu entry." }
        Button { text: inst.installed ? "Install this version over it" : "Install NekoNT"; highlighted: !inst.installed
                 visible: !inst.runningInstalled; enabled: !backend.busy; onClicked: backend.installHere() }
        Rectangle { Layout.fillWidth: true; height: 1; color: "#262a36" }

        // update
        Label { text: "Update"; font.pixelSize: 16 }
        Label { Layout.fillWidth: true; wrapMode: Text.Wrap; color: "#b7bcd1"; font.pixelSize: 12
                text: "Nothing is downloaded until you press Download. The package is checked against the release's SHA256SUMS before it is unpacked. Your programs, settings and saves are not touched, and the previous version is kept for roll back." }
        RowLayout { spacing: 10
            Button { text: "Check for updates"; enabled: upd.state !== "checking" && !upd.busy; onClicked: backend.checkForUpdates() }
            Button { text: "Download and install " + (upd.version ? upd.version : ""); highlighted: true; visible: upd.state === "available"; enabled: !upd.busy
                     onClicked: backend.installUpdate() }
            Button { text: "Roll back to the previous version"; flat: true; visible: inst.hasOld && !upd.busy; onClicked: backend.rollbackUpdate() }
        }
        Label { Layout.fillWidth: true; wrapMode: Text.Wrap
                visible: upd.state !== undefined && upd.state !== ""
                color: upd.state === "error" ? "#e66" : upd.state === "installed" ? "#6c6" : "#e8e8ef"
                text: upd.state === "checking" ? "Checking..."
                    : upd.state === "uptodate" ? "You have the newest release (" + upd.version + ")."
                    : upd.state === "none" ? "No NekoNT release with a Linux package has been published yet."
                    : upd.state === "available" ? "NekoNT " + upd.version + (upd.prerelease ? " (pre-release)" : "") + " is available" + (upd.size ? " (" + Math.round(upd.size / 1048576) + " MB)" : "") + "."
                    : upd.state === "installed" ? "Installed. Restart the manager to use it."
                    : upd.state === "error" ? upd.error : "" }
        ProgressBar { Layout.fillWidth: true; visible: upd.busy === true; value: upd.progress ? upd.progress : 0 }
        ScrollView { Layout.fillWidth: true; Layout.fillHeight: true; visible: upd.state === "available" && !!upd.notes
            TextArea { readOnly: true; text: upd.notes ? upd.notes : ""; wrapMode: TextArea.Wrap; font.pixelSize: 12
                       background: Rectangle { color: "#0f1116"; radius: 6 } } }
        Item { Layout.fillHeight: true }
    }
}
