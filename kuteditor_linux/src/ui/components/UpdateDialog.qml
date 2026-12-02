import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Window {
    id: root
    title: qsTr("Actualizaciones de KutEditor")
    width: 500
    height: 440
    minimumWidth: 440
    minimumHeight: 380
    flags: Qt.Dialog | Qt.WindowTitleHint | Qt.WindowCloseButtonHint
    modality: Qt.ApplicationModal
    color: "#22252a"
    visible: false

    function open() {
        visible = true
        raise()
        requestActivate()
    }
    function close() {
        if (!UpdateManager.installing)
            visible = false
    }

    function formatSize(bytes) {
        if (!bytes || bytes <= 0) return ""
        if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(0) + " KB"
        return (bytes / (1024 * 1024)).toFixed(1) + " MB"
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 20
        spacing: 14

        // Encabezado
        RowLayout {
            Layout.fillWidth: true
            spacing: 12

            Rectangle {
                width: 42
                height: 42
                radius: 10
                color: UpdateManager.updateAvailable ? "#2e7d32" : "#34383d"
                Text {
                    anchors.centerIn: parent
                    text: UpdateManager.restartRequired ? "✓" : (UpdateManager.updateAvailable ? "↓" : "i")
                    color: "#ecf0f1"
                    font.pixelSize: 20
                    font.bold: true
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Text {
                    text: UpdateManager.restartRequired
                          ? qsTr("Actualización lista")
                          : (UpdateManager.updateAvailable
                             ? qsTr("Nueva versión disponible: v%1").arg(UpdateManager.latestVersion)
                             : qsTr("Estado de actualizaciones"))
                    color: "#ecf0f1"
                    font.pixelSize: 16
                    font.bold: true
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Text {
                    text: qsTr("Versión instalada: v%1").arg(UpdateManager.currentVersion)
                    color: "#95a5a6"
                    font.pixelSize: 12
                }
            }
        }

        // Selector de formato/paquete si hay más de uno disponible
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 6
            visible: UpdateManager.updateAvailable && UpdateManager.availablePackages.length > 0

            Text {
                text: qsTr("Paquete a descargar e instalar:")
                color: "#bdc3c7"
                font.pixelSize: 12
                font.bold: true
            }

            ComboBox {
                id: pkgCombo
                Layout.fillWidth: true
                enabled: !UpdateManager.downloading && !UpdateManager.installing
                model: UpdateManager.availablePackages
                textRole: "label"
                onActivated: function(idx) { UpdateManager.selectPackage(idx) }
            }

            Text {
                visible: UpdateManager.packageSizeBytes > 0
                text: qsTr("Tamaño aproximado: %1").arg(root.formatSize(UpdateManager.packageSizeBytes))
                color: "#95a5a6"
                font.pixelSize: 11
            }
        }

        // Notas de la versión
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: "#1b1d21"
            border.color: "#3c4146"
            border.width: 1
            radius: 6

            ScrollView {
                anchors.fill: parent
                anchors.margins: 10
                clip: true

                TextArea {
                    readOnly: true
                    wrapMode: Text.WordWrap
                    color: "#dcdde1"
                    font.pixelSize: 12
                    background: null
                    text: UpdateManager.releaseNotes !== ""
                          ? UpdateManager.releaseNotes
                          : (UpdateManager.statusMessage !== ""
                             ? UpdateManager.statusMessage
                             : qsTr("Comprueba si hay nuevas versiones de KutEditor disponibles en GitHub."))
                }
            }
        }

        // Barra de progreso durante descarga o instalación
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 4
            visible: UpdateManager.checking || UpdateManager.downloading || UpdateManager.installing

            ProgressBar {
                Layout.fillWidth: true
                indeterminate: UpdateManager.checking || UpdateManager.installing || UpdateManager.downloadProgress <= 0
                value: UpdateManager.downloadProgress
            }

            Text {
                Layout.fillWidth: true
                text: UpdateManager.downloading && UpdateManager.downloadProgress > 0
                      ? qsTr("%1 (%2%)").arg(UpdateManager.statusMessage).arg(Math.round(UpdateManager.downloadProgress * 100))
                      : UpdateManager.statusMessage
                color: "#bdc3c7"
                font.pixelSize: 12
                elide: Text.ElideRight
            }
        }

        // Mensaje de error o éxito
        Text {
            Layout.fillWidth: true
            visible: UpdateManager.errorMessage !== "" || (UpdateManager.restartRequired && UpdateManager.statusMessage !== "")
            wrapMode: Text.WordWrap
            font.pixelSize: 12
            color: UpdateManager.errorMessage !== "" ? "#e74c3c" : "#2ecc71"
            text: UpdateManager.errorMessage !== "" ? UpdateManager.errorMessage : UpdateManager.statusMessage
        }

        // Botones de acción
        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            Button {
                text: qsTr("Ver en GitHub")
                visible: UpdateManager.updateAvailable || UpdateManager.releaseUrl !== ""
                onClicked: UpdateManager.openReleasePage()
            }

            Item { Layout.fillWidth: true }

            Button {
                text: qsTr("Buscar de nuevo")
                visible: !UpdateManager.downloading && !UpdateManager.installing && !UpdateManager.restartRequired
                enabled: !UpdateManager.checking
                onClicked: UpdateManager.checkForUpdates(false)
            }

            Button {
                text: qsTr("Cancelar descarga")
                visible: UpdateManager.downloading
                onClicked: UpdateManager.cancelDownload()
            }

            Button {
                text: qsTr("Descargar e instalar")
                visible: UpdateManager.updateAvailable && UpdateManager.packageUrl !== "" && !UpdateManager.downloading && !UpdateManager.installing && !UpdateManager.restartRequired
                highlighted: true
                onClicked: UpdateManager.downloadAndInstall()
            }

            Button {
                text: qsTr("Reiniciar KutEditor")
                visible: UpdateManager.restartRequired
                highlighted: true
                onClicked: UpdateManager.restartApplication()
            }

            Button {
                text: qsTr("Cerrar")
                enabled: !UpdateManager.installing
                onClicked: root.close()
            }
        }
    }
}
