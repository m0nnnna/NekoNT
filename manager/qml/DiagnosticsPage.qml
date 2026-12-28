import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    property var checks: backend.runChecks()
    property string selId: backend.apps.length ? backend.apps[0].id : ""
    ColumnLayout {
        anchors.fill: parent; anchors.margins: 20; spacing: 10
        RowLayout {
            Label { text: "Diagnostics"; font.pixelSize: 26; font.bold: true; Layout.fillWidth: true }
            Button { text: "Re-check"; onClicked: checks = backend.runChecks() }
            Button { text: "Open logs folder"; onClicked: backend.openLogs() }
            Button { text: "Export problem report"; highlighted: true; onClicked: backend.exportReport() }
        }
        Repeater {
            model: checks
            delegate: RowLayout { Layout.fillWidth: true
                Label { text: modelData.ok ? "OK" : "FAIL"; color: modelData.ok ? "#6c6" : "#e66"; Layout.preferredWidth: 40 }
                Label { text: modelData.name; Layout.preferredWidth: 240 }
                Label { text: modelData.detail; color: "#a8aec5"; elide: Text.ElideMiddle; Layout.fillWidth: true } }
        }
        RowLayout {
            Label { text: "Log for:" }
            ComboBox { model: backend.apps; textRole: "name"; onActivated: { selId = backend.apps[currentIndex].id; log.text = backend.logTail(selId) }
                       onModelChanged: if (backend.apps.length) log.text = backend.logTail(selId) }
            Button { text: "Refresh"; onClicked: log.text = backend.logTail(selId) }
        }
        ScrollView { Layout.fillWidth: true; Layout.fillHeight: true
            TextArea { id: log; readOnly: true; font.family: "monospace"; font.pixelSize: 11; wrapMode: TextArea.NoWrap
                       background: Rectangle { color: "#0f1116"; radius: 6 } } }
    }
}
