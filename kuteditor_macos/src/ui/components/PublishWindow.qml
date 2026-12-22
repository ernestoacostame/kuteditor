import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs
import KutIcons 1.0

/**
 * PublishDialog.qml — Diálogo de publicación a KutPod.
 *
 * Flujo:
 *  1. Si no logueado → muestra mini-login.
 *  2. Si logueado → permite escoger podcast destino + revisar metadata.
 *  3. Botón "Publicar" ejecuta export-a-temp + upload con barra de progreso.
 *
 * Datos pre-rellenados desde ProjectIO.metadata y ChapterModel.
 */
Rectangle {
    id: pubWin
    color: "#22252a"
    clip: true
    property var appRoot: null
    readonly property bool whisperActive: FeatureWhisper && (appRoot ? appRoot.enableTranscription : false)

    property bool editMode: false
    property string editEpisodeId: ""

    function close() {
        if (appRoot) appRoot.closeRightTab("publish")
    }
    property var activeLocalPodcast: null
    
    

    // Configuración de exportación (heredada de main.qml)
    property int prefSampleRate: 48000
    property real normalizeLUFS: -16.0
    property string transcriptPath: ""

    // Estado interno
    property string _selectedPodcastId: ""
    property string _selectedPodcastName: ""
    property string _tmpExportPath: ""
    property int    _progress: 0
    property string _statusMsg: ""
    property string _errorMsg: ""
    property string _episodeUrl: ""
    property bool   _publishing: false
    // Portada temporal exclusiva para este episodio (no reemplaza la del proyecto ni la del podcast)
    property string customEpisodeCoverPath: ""
    // Capítulos cargados desde JSON cuando no hay capítulos en el editor
    property var    customChapters: []
    property string customChaptersPath: ""
    property string chaptersJsonError: ""
    // Pista con transcripción Whisper detectada (-1 si no hay)
    property int    _detectedWhisperTrack: -1
    // Evita sobrescribir el borrador del formulario al cerrar y reabrir la pestaña
    property bool   _formPopulated: false
    // Episodio/temporada detectados desde KutPod (último ep + 1)
    property int _kutpodNextEpisode: -1
    property int _kutpodSeason: -1

    function resetState() {
        _selectedPodcastId = ""
        _selectedPodcastName = ""
        _tmpExportPath = ""
        _progress = 0
        _statusMsg = ""
        _errorMsg = ""
        _episodeUrl = ""
        _publishing = false
        customEpisodeCoverPath = ""
        customChapters = []
        customChaptersPath = ""
        chaptersJsonError = ""
        _kutpodNextEpisode = -1
        _kutpodSeason = -1
    }

    function _refreshWhisperDetection() {
        if (!pubWin.whisperActive) {
            _detectedWhisperTrack = -1
            return
        }
        for (let i = 0; i < TrackModel.count; i++) {
            if (Transcription.hasTranscription(i)) {
                _detectedWhisperTrack = i
                return
            }
        }
        _detectedWhisperTrack = -1
    }

    function loadChaptersJson(path) {
        chaptersJsonError = ""
        if (!path || path === "") {
            customChapters = []
            customChaptersPath = ""
            return
        }
        try {
            const raw = FileHelper.readTextFile(path)
            if (!raw || raw.trim() === "") {
                customChapters = []
                customChaptersPath = ""
                chaptersJsonError = qsTr("El archivo JSON está vacío.")
                return
            }
            const parsed = JSON.parse(raw)
            const arr = Array.isArray(parsed)
                ? parsed
                : (parsed && Array.isArray(parsed.chapters) ? parsed.chapters : null)
            if (!arr || arr.length === 0) {
                customChapters = []
                customChaptersPath = ""
                chaptersJsonError = qsTr("El JSON no contiene capítulos válidos.")
                return
            }
            const normalized = []
            for (let i = 0; i < arr.length; i++) {
                const item = arr[i]
                if (!item || typeof item !== "object") continue
                const st = Number(item.startTime)
                const title = item.title !== undefined ? String(item.title) : ""
                if (!isFinite(st) || st < 0 || title.trim() === "") continue
                const entry = { startTime: st, title: title }
                if (item.url && String(item.url).trim() !== "") entry.url = String(item.url)
                if (item.img && String(item.img).trim() !== "") entry.img = String(item.img)
                else if (item.artwork && String(item.artwork).trim() !== "") entry.img = String(item.artwork)
                normalized.push(entry)
            }
            if (normalized.length === 0) {
                customChapters = []
                customChaptersPath = ""
                chaptersJsonError = qsTr("No se encontraron capítulos con startTime y title.")
                return
            }
            normalized.sort(function(a, b) { return a.startTime - b.startTime })
            customChapters = normalized
            customChaptersPath = path
        } catch (e) {
            customChapters = []
            customChaptersPath = ""
            chaptersJsonError = qsTr("JSON inválido: %1").arg(e.message)
        }
    }

    Connections {
        target: Transcription
        function onTranscriptionFinished() { pubWin._refreshWhisperDetection() }
        function onTranscriptionStateChanged() { pubWin._refreshWhisperDetection() }
    }
    Connections {
        target: ProjectIO
        function onProjectLoaded() {
            pubWin._formPopulated = false
            pubWin.resetState()
        }
    }
    Connections {
        target: TrackModel
        function onCountChanged() {
            if (TrackModel.count === 0) {
                pubWin._formPopulated = false
                pubWin.resetState()
            }
        }
    }

    function _normalizeName(str) {
        if (!str) return ""
        return String(str)
            .toLowerCase()
            .normalize("NFD")
            .replace(/[\u0300-\u036f]/g, "")
            .replace(/[^a-z0-9\s-]/g, "")
            .replace(/-/g, " ")
            .replace(/\s+/g, " ")
            .trim()
    }

    signal publishWindowOpened()

    function _writeField(objectName, value) {
        const form = pubStack.currentItem
        if (!form) return
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (var i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        if (t) t.text = value
    }

    function _writeNumberField(objectName, value) {
        const form = pubStack.currentItem
        if (!form) return
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (var i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        if (t) t.value = value
    }

    function _writeCheckField(objectName, value) {
        const form = pubStack.currentItem
        if (!form) return
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (var i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        if (t) t.checked = value
    }

    function _writeComboValueField(objectName, value) {
        const form = pubStack.currentItem
        if (!form) return
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (var i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        if (t) {
            var index = -1
            for (var i = 0; i < t.model.length; i++) {
                if (t.model[i].value === value) {
                    index = i
                    break
                }
            }
            if (index !== -1) {
                t.currentIndex = index
            }
        }
    }

    function resetForm() {
        var md = {}
        if (pubWin.editMode && pubWin._pendingPayload) {
            md = {
                title: pubWin._pendingPayload.title || "",
                description: pubWin._pendingPayload.description || "",
                episode: pubWin._pendingPayload.episodeNumber || 0,
                season: pubWin._pendingPayload.seasonNumber || 1,
                author: pubWin._pendingPayload.author || "",
                publishAt: pubWin._pendingPayload.publishAt || "",
                episodeType: pubWin._pendingPayload.episodeType || "full"
            }
        } else {
            md = pubWin.projectMeta()
            if (ProjectIO.metadata && ProjectIO.metadata.episodeType) {
                md.episodeType = ProjectIO.metadata.episodeType
            } else {
                md.episodeType = "full"
            }
        }

        var name = ""
        var projMd = ProjectIO.metadata
        if (projMd && projMd.podcast) {
            name = projMd.podcast
        } else if (ProjectIO.currentDisplayName) {
            var parts = ProjectIO.currentDisplayName.split("/")
            if (parts.length > 1) name = parts[0].trim()
        }
        if (!name && pubWin.activeLocalPodcast) {
            name = pubWin.activeLocalPodcast.name || pubWin.activeLocalPodcast.title || ""
        }
        
        _writeField("podcastField", name)
        _writeField("titleField", md.title)
        _writeField("descField", md.description)
        _writeNumberField("epField", md.episode)
        _writeNumberField("seasonField", md.season)
        _writeComboValueField("epTypeCombo", md.episodeType)
        _writeField("authorField", md.author)
        
        var hasPublishAt = (md.publishAt && md.publishAt !== "")
        _writeCheckField("scheduleCheck", hasPublishAt)
        if (hasPublishAt) {
            _writeField("scheduleField", md.publishAt)
        } else {
            var d = new Date()
            d.setHours(d.getHours() + 1)
            _writeField("scheduleField", Qt.formatDateTime(d, "yyyy-MM-dd hh:mm"))
        }

        if (!pubWin.editMode) {
            pubWin.transcriptPath = ""
            pubWin.customEpisodeCoverPath = ""
            pubWin.customChapters = []
            pubWin.customChaptersPath = ""
            pubWin.chaptersJsonError = ""
        }
        pubWin._refreshWhisperDetection()
    }

    // Timer de reintento: si tras abrir la ventana _selectedPodcastId sigue
    // vacío (porque fetchPodcasts no había respondido aún), volver a intentar.
    Timer {
        id: _resolveRetryTimer
        interval: 500; repeat: true; running: false
        property int _attempts: 0
        onTriggered: {
            if (pubWin._selectedPodcastId !== "" || _attempts >= 10) {
                running = false
                _attempts = 0
                return
            }
            _attempts++
            console.log("[PublishWindow] Reintento resolve #" + _attempts)
            pubWin._resolveFromProject()
        }
    }

    function open() {
        _tmpExportPath = ""
        _progress = 0
        _statusMsg = ""
        _errorMsg = ""
        _episodeUrl = ""
        _publishing = false
        _kutpodNextEpisode = -1
        _kutpodSeason = -1
        _selectedPodcastId = ""
        _selectedPodcastName = ""

        const wasOnForm = pubStack.currentItem && pubStack.currentItem.objectName === "publishFormPage"
        if (pubStack.depth > 1) {
            pubStack.pop(null, StackView.Immediate)
        }
        if (!pubStack.currentItem || pubStack.currentItem.objectName !== "publishFormPage") {
            pubStack.replace(pubStack.currentItem, formPage, StackView.Immediate)
        }
        if (appRoot) appRoot.openRightTab("publish")

        if (pubWin.editMode) {
            resetForm()
            _formPopulated = false
        } else if (!_formPopulated || !wasOnForm) {
            resetForm()
            _formPopulated = true
        } else {
            _refreshWhisperDetection()
        }

        if (KutPod.loggedIn) {
            KutPod.fetchPodcasts()
            _resolveFromProject()
            // Iniciar reintento por si los podcasts aún no están cargados
            _resolveRetryTimer._attempts = 0
            _resolveRetryTimer.running = true
        }
        publishWindowOpened()
    }

    // Resolve podcast ID from project metadata (called from open and from formPage)
    function _resolveFromProject() {
        var md = ProjectIO.metadata
        var name = ""
        if (md && md.podcast) {
            name = md.podcast
        } else if (ProjectIO.currentDisplayName) {
            var parts = ProjectIO.currentDisplayName.split("/")
            if (parts.length > 1) name = parts[0].trim()
        }
        if (!name && pubWin.activeLocalPodcast) {
            name = pubWin.activeLocalPodcast.name || pubWin.activeLocalPodcast.title || ""
        }
        console.log("[PublishWindow] _resolveFromProject: name='" + name + "'")
        if (!name) {
            console.log("[PublishWindow] No se encontró nombre de podcast en metadata/displayName/activeLocal")
            return
        }
        var normName = _normalizeName(name)
        var pods = KutPod.podcasts
        console.log("[PublishWindow] Podcasts disponibles: " + (pods ? pods.length : 0))
        if (!pods || pods.length === 0) return
        for (var i = 0; i < pods.length; i++) {
            var p = pods[i]
            var normPName = _normalizeName(p.name || p.title)
            var normSlug = _normalizeName(p.slug)
            console.log("[PublishWindow]   Comparando '" + name + "' / norm='" + normName + "' con podcast: name='" + p.name + "' slug='" + p.slug + "' normPName='" + normPName + "' normSlug='" + normSlug + "'")
            if (normPName === normName || normSlug === normName) {
                _selectedPodcastId   = String(p.id)
                _selectedPodcastName = p.name || p.title || ""
                console.log("[PublishWindow] ✓ Match exacto: id=" + _selectedPodcastId + " name='" + _selectedPodcastName + "'")
                _fetchLastEpisodeFromKutPod()
                _writeField("podcastField", _selectedPodcastName)
                _resolveRetryTimer.running = false
                return
            }
        }
        for (var j = 0; j < pods.length; j++) {
            var p2 = pods[j]
            var normPName2 = _normalizeName(p2.name || p2.title)
            var normSlug2 = _normalizeName(p2.slug)
            if (normPName2.indexOf(normName) !== -1 || normName.indexOf(normPName2) !== -1 ||
                normSlug2.indexOf(normName) !== -1 || normName.indexOf(normSlug2) !== -1) {
                _selectedPodcastId   = String(p2.id)
                _selectedPodcastName = p2.name || p2.title || ""
                console.log("[PublishWindow] ✓ Match parcial: id=" + _selectedPodcastId + " name='" + _selectedPodcastName + "'")
                _fetchLastEpisodeFromKutPod()
                _writeField("podcastField", _selectedPodcastName)
                _resolveRetryTimer.running = false
                return
            }
        }
        console.log("[PublishWindow] ✗ No se encontró match para '" + name + "'")
    }

    // ── Consultar último episodio desde KutPod ─────────────────────
    function _fetchLastEpisodeFromKutPod() {
        if (!KutPod.loggedIn || _selectedPodcastId === "") return
        // Pedir page=1, per_page=1 para obtener solo el último episodio
        KutPod.fetchEpisodes(_selectedPodcastId, 1, 1, "")
    }

    // ── Pre-rellenar metadata desde el proyecto ──────────────────────
    function projectMeta() {
        const m = ProjectIO.metadata || {}
        return {
            title:       m.title       || "",
            description: m.description || "",
            episode:     pubWin._kutpodNextEpisode >= 0
                             ? pubWin._kutpodNextEpisode
                             : (m.episode || 0),
            season:      pubWin._kutpodSeason >= 0
                             ? pubWin._kutpodSeason
                             : (m.season || 1),
            author:      m.podcaster   || "",
            publishAt:   m.publishAt   || ""
        }
    }

    // Re-resolve podcast when the server responds with the podcasts list
    Connections {
        target: KutPod
        function onPodcastsChanged() {
            if (pubWin.visible) {
                pubWin._resolveFromProject()
            }
        }
        function onEpisodesLoaded(podcastId, items, total, page, pages) {
            // Solo procesar si es la respuesta de nuestro podcast
            if (!pubWin.visible) return
            if (podcastId !== pubWin._selectedPodcastId) return
            if (pubWin.editMode) return  // En edición no auto-detectamos

            // Buscar el número máximo de episodio y la temporada
            var maxEp = 0
            var season = 1
            for (var i = 0; i < items.length; i++) {
                var ep = items[i]
                var epNum = Number(ep.number || ep.episode || 0)
                var epSeason = Number(ep.season || 1)
                if (epNum > maxEp) {
                    maxEp = epNum
                    season = epSeason
                }
            }
            // Si total > items.length, el maxEp del server puede ser mayor.
            // Usamos total como fallback si no hay episode numbers.
            if (maxEp === 0 && total > 0) maxEp = total

            pubWin._kutpodNextEpisode = maxEp + 1
            pubWin._kutpodSeason = season

            // Actualizar los SpinBox si el formulario está visible
            var form = pubStack.currentItem
            if (form) {
                pubWin._updateSpinBox(form, "epField", maxEp + 1)
                pubWin._updateSpinBox(form, "seasonField", season)
            }
        }
    }

    function _updateSpinBox(root, objectName, value) {
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            var c = node.children || []
            for (var i = 0; i < c.length; i++) {
                var f = find(c[i])
                if (f) return f
            }
            return null
        }
        var sb = find(root)
        if (sb) sb.value = value
    }

    StackView {
        id: pubStack
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: pubFooter.visible ? pubFooter.top : parent.bottom
        initialItem: KutPod.loggedIn ? formPage : loginMini
    }

    // ── Mini-login ──────────────────────────────────────────────────
    Component {
        id: loginMini
        Item {
            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 24
                spacing: 12

                Label {
                    text: qsTr("Conecta con KutPod para publicar")
                    font.pixelSize: 16; font.bold: true
                    color: palette.text
                }
                Label { text: qsTr("URL"); color: palette.text }
                TextField { id: lu; Layout.fillWidth: true
                    placeholderText: "https://www.tupodcast.com"
                    text: KutPod.baseUrl || "https://"
                    color: palette.text
                    placeholderTextColor: "#95a5a6"
                    palette.text: palette.text
                    palette.placeholderText: "#95a5a6"
                }
                Label { text: qsTr("Usuario"); color: palette.text }
                TextField { id: lus; Layout.fillWidth: true; text: KutPod.currentUser
                    color: palette.text
                    placeholderTextColor: "#95a5a6"
                    palette.text: palette.text
                    palette.placeholderText: "#95a5a6"
                }
                Label { text: qsTr("Contraseña"); color: palette.text }
                TextField { id: lp; Layout.fillWidth: true; echoMode: TextInput.Password
                    color: palette.text
                    placeholderTextColor: "#95a5a6"
                    palette.text: palette.text
                    palette.placeholderText: "#95a5a6"
                }
                Label {
                    id: miniErr; color: "#e74c3c"; wrapMode: Text.WordWrap
                    Layout.fillWidth: true; visible: text !== ""
                }
                Item { Layout.fillHeight: true }
                RowLayout {
                    Layout.fillWidth: true
                    Button { text: qsTr("Cancelar"); leftPadding: 14; rightPadding: 14; topPadding: 6; bottomPadding: 6; onClicked: pubWin.close() }
                    Item { Layout.fillWidth: true }
                    BusyIndicator { running: KutPod.busy; visible: KutPod.busy }
                    Button {
                        text: qsTr("Iniciar sesión")
                        highlighted: true
                        leftPadding: 16; rightPadding: 16; topPadding: 7; bottomPadding: 7
                        enabled: !KutPod.busy && lu.text.length > 4
                              && lus.text.length > 0 && lp.text.length > 0
                        onClicked: {
                            miniErr.text = ""
                            KutPod.login(lu.text.trim(), lus.text.trim(), lp.text)
                        }
                    }
                }
                Connections {
                    target: KutPod
                    function onLoginSuccess(user) {
                        KutPod.fetchPodcasts()
                        pubStack.replace(pubStack.currentItem, formPage, StackView.Immediate)
                        pubWin.resetForm()
                        pubWin._resolveFromProject()
                    }
                    function onLoginFailed(reason) { miniErr.text = reason }
                }
            }
        }
    }

    // ── Formulario de publicación ───────────────────────────────────
    Component {
        id: formPage
        Item {
            objectName: "publishFormPage"
            property var meta: {
                if (pubWin.editMode && pubWin._pendingPayload) {
                    return {
                        title: pubWin._pendingPayload.title || "",
                        description: pubWin._pendingPayload.description || "",
                        episode: pubWin._pendingPayload.episodeNumber || 0,
                        season: pubWin._pendingPayload.seasonNumber || 1,
                        author: pubWin._pendingPayload.author || "",
                        publishAt: pubWin._pendingPayload.publishAt || ""
                    }
                }
                return pubWin.projectMeta()
            }

            ScrollView {
                anchors.fill: parent
                anchors.margins: 18
                clip: true
                contentWidth: availableWidth

                ColumnLayout {
                    id: pubCol
                    width: parent.width
                    spacing: 12

                    // Selector de podcast — usa el nombre del metadata del proyecto
                    // (mismo enfoque que ExportDialog: lee ProjectIO.metadata.podcast)
                    Label { text: qsTr("Podcast destino"); color: palette.text; font.bold: true }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8
                        TextField {
                            id: podcastField
                            objectName: "podcastField"
                            Layout.fillWidth: true
                            readOnly: true
                            color: palette.text
                            text: {
                                // Leer directamente del metadata del proyecto, igual que Export
                                var md = ProjectIO.metadata
                                if (md && md.podcast) return md.podcast
                                // Fallback: nombre del displayName
                                if (ProjectIO.currentDisplayName) {
                                    var parts = ProjectIO.currentDisplayName.split("/")
                                    if (parts.length > 1) return parts[0].trim()
                                }
                                // Fallback: podcast seleccionado en la biblioteca local
                                if (pubWin.activeLocalPodcast) {
                                    return pubWin.activeLocalPodcast.name || pubWin.activeLocalPodcast.title || ""
                                }
                                return ""
                            }
                        }
                        Button {
                            text: qsTr("Cambiar…")
                            leftPadding: 14; rightPadding: 14; topPadding: 6; bottomPadding: 6
                            onClicked: podcastPopup.open()
                        }
                    }

                    // Popup para cambiar podcast manualmente
                    Popup {
                        id: podcastPopup
                        modal: true
                        anchors.centerIn: parent
                        width: 400
                        height: Math.min(300, podcastListView.contentHeight + 60)
                        padding: 12
                        ColumnLayout {
                            anchors.fill: parent
                            Label { text: qsTr("Seleccionar podcast"); font.bold: true; color: palette.text }
                            ListView {
                                id: podcastListView
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                clip: true
                                model: KutPod.podcasts
                                delegate: ItemDelegate {
                                    width: podcastListView.width
                                    text: modelData.name || modelData.title || ""
                                    highlighted: String(modelData.id) === pubWin._selectedPodcastId
                                    onClicked: {
                                        pubWin._selectedPodcastId   = String(modelData.id)
                                        pubWin._selectedPodcastName = modelData.name || modelData.title || ""
                                        podcastField.text = pubWin._selectedPodcastName
                                        podcastPopup.close()
                                        pubWin._fetchLastEpisodeFromKutPod()
                                    }
                                }
                            }
                        }
                    }

                    // Resolver el podcast ID al abrir la ventana
                    Connections {
                        target: pubWin
                        function onVisibleChanged() {
                            if (pubWin.visible) pubCol.resolveId()
                        }
                    }
                    Connections {
                        target: KutPod
                        function onPodcastsChanged() { pubCol.resolveId() }
                    }
                    Timer {
                        id: resolveTimer
                        interval: 200; repeat: true
                        running: pubWin.visible && pubWin._selectedPodcastId === ""
                        onTriggered: pubCol.resolveId()
                    }
                    function resolveId() {
                        var name = podcastField.text.trim()
                        if (!name) return
                        var normName = pubWin._normalizeName(name)
                        var pods = KutPod.podcasts
                        if (!pods || pods.length === 0) return
                        for (var i = 0; i < pods.length; i++) {
                            var p = pods[i]
                            var normPName = pubWin._normalizeName(p.name || p.title)
                            var normSlug = pubWin._normalizeName(p.slug)
                            if (normPName === normName || normSlug === normName) {
                                pubWin._selectedPodcastId   = String(p.id)
                                pubWin._selectedPodcastName = p.name || p.title || ""
                                return
                            }
                        }
                        for (var j = 0; j < pods.length; j++) {
                            var p2 = pods[j]
                            var normPName2 = pubWin._normalizeName(p2.name || p2.title)
                            var normSlug2 = pubWin._normalizeName(p2.slug)
                            if (normPName2.indexOf(normName) !== -1 || normName.indexOf(normPName2) !== -1 ||
                                normSlug2.indexOf(normName) !== -1 || normName.indexOf(normSlug2) !== -1) {
                                pubWin._selectedPodcastId   = String(p2.id)
                                pubWin._selectedPodcastName = p2.name || p2.title || ""
                                return
                            }
                        }
                    }

                    Rectangle { Layout.fillWidth: true; height: 1; color: palette.mid }

                    // Título
                    Label { text: qsTr("Título"); color: palette.text }
                    TextField {
                        id: titleField
                        objectName: "titleField"
                        Layout.fillWidth: true
                        text: meta.title
                        color: palette.text
                        placeholderTextColor: "#95a5a6"
                        palette.text: palette.text
                        palette.placeholderText: "#95a5a6"
                    }

                    // Descripción
                    Label { text: qsTr("Descripción / notas"); color: palette.text }
                    ScrollView {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 100
                        background: Rectangle {
                            color: "#1f2226"
                            radius: 4
                            border.color: "#3d4146"
                        }
                        TextArea {
                            id: descField
                            objectName: "descField"
                            text: meta.description
                            wrapMode: TextArea.Wrap
                            color: palette.text
                        }
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        columns: 4
                        columnSpacing: 12
                        rowSpacing: 6

                        Label { text: qsTr("Episodio"); color: palette.text }
                        SpinBox {
                            id: epField
                            objectName: "epField"
                            Layout.fillWidth: true
                            from: 0; to: 99999
                            value: meta.episode
                            editable: true
                            enabled: true
                        }
                        Label { text: qsTr("Temporada"); color: palette.text }
                        SpinBox {
                            id: seasonField
                            objectName: "seasonField"
                            Layout.fillWidth: true
                            from: 0; to: 99
                            value: meta.season
                            editable: true
                            enabled: true
                        }
                    }

                    Label { text: qsTr("Tipo de episodio"); color: palette.text }
                    ComboBox {
                        id: epTypeCombo
                        objectName: "epTypeCombo"
                        Layout.fillWidth: true
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            { text: qsTr("Full (Completo)"), value: "full" },
                            { text: qsTr("Trailer"), value: "trailer" },
                            { text: qsTr("Bonus (Extra)"), value: "bonus" }
                        ]
                        Component.onCompleted: {
                            var targetType = "full"
                            if (pubWin.editMode && pubWin._pendingPayload && pubWin._pendingPayload.episodeType) {
                                targetType = pubWin._pendingPayload.episodeType
                            } else if (ProjectIO.metadata && ProjectIO.metadata.episodeType) {
                                targetType = ProjectIO.metadata.episodeType
                            }
                            for (var i = 0; i < model.length; i++) {
                                if (model[i].value === targetType) {
                                    currentIndex = i
                                    break
                                }
                            }
                        }
                    }

                    Label { text: qsTr("Autor / podcaster"); color: palette.text }
                    TextField {
                        id: authorField
                        objectName: "authorField"
                        Layout.fillWidth: true
                        text: meta.author
                        color: palette.text
                        placeholderTextColor: "#95a5a6"
                        palette.text: palette.text
                        palette.placeholderText: "#95a5a6"
                    }

                    Rectangle { Layout.fillWidth: true; height: 1; color: palette.mid }

                    CheckBox {
                        id: scheduleCheck
                        objectName: "scheduleCheck"
                        text: qsTr("Programar publicación")
                        checked: meta.publishAt && meta.publishAt !== ""
                        palette.windowText: "#ecf0f1"
                        palette.text: "#ecf0f1"
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        visible: scheduleCheck.checked
                        spacing: 12

                        Label {
                            text: qsTr("Fecha y hora")
                            color: palette.text
                        }
                        TextField {
                            id: scheduleField
                            objectName: "scheduleField"
                            Layout.fillWidth: true
                            placeholderText: "YYYY-MM-DD HH:MM"
                            text: meta.publishAt ? meta.publishAt : (function() {
                                var d = new Date();
                                d.setHours(d.getHours() + 1);
                                // Mostrar en formato estándar legible
                                return Qt.formatDateTime(d, "yyyy-MM-dd hh:mm");
                            })()
                            color: palette.text
                            placeholderTextColor: "#95a5a6"
                            palette.text: palette.text
                            palette.placeholderText: "#95a5a6"
                        }
                        // Mostrar la zona horaria detectada del sistema
                        Label {
                            text: {
                                var d = new Date()
                                var offset = -d.getTimezoneOffset()
                                var sign = offset >= 0 ? "+" : "-"
                                var h = Math.floor(Math.abs(offset) / 60)
                                var m = Math.abs(offset) % 60
                                return "UTC" + sign + (h < 10 ? "0" : "") + h + ":" + (m < 10 ? "0" : "") + m
                            }
                            color: palette.placeholderText
                            font.pixelSize: 11
                        }
                    }

                    Rectangle { Layout.fillWidth: true; height: 1; color: palette.mid }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 16
                        Layout.alignment: Qt.AlignTop

                        // Columna izquierda: Portada del episodio (opcional)
                        ColumnLayout {
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            Layout.alignment: Qt.AlignTop
                            spacing: 8

                            Label {
                                text: qsTr("Portada del episodio (opcional)")
                                color: palette.text
                                font.bold: true
                            }

                            RowLayout {
                                spacing: 10
                                Layout.fillWidth: true

                                Rectangle {
                                    id: customCoverBox
                                    implicitWidth: 54
                                    implicitHeight: 54
                                    color: "#1f2226"
                                    radius: 6
                                    border.color: pubWin.customEpisodeCoverPath !== "" ? palette.highlight : palette.mid
                                    clip: true

                                    Image {
                                        anchors.fill: parent
                                        anchors.margins: 2
                                        source: pubWin.customEpisodeCoverPath !== "" ? ("file://" + pubWin.customEpisodeCoverPath) : ""
                                        visible: pubWin.customEpisodeCoverPath !== ""
                                        fillMode: Image.PreserveAspectCrop
                                        asynchronous: true
                                        cache: false
                                    }

                                    Label {
                                        anchors.centerIn: parent
                                        visible: pubWin.customEpisodeCoverPath === ""
                                        text: qsTr("Por defecto\ndel podcast")
                                        color: palette.placeholderText
                                        font.pixelSize: 8
                                        horizontalAlignment: Text.AlignHCenter
                                    }

                                    MouseArea {
                                        id: customCoverHover
                                        anchors.fill: parent
                                        hoverEnabled: true
                                    }
                                    ToolTip {
                                        visible: customCoverHover.containsMouse
                                        delay: 500
                                        text: qsTr("Asigna una portada exclusiva para este episodio. Si no seleccionas ninguna, se usará la portada por defecto del podcast o las portadas de los capítulos.")
                                    }
                                }

                                ColumnLayout {
                                    spacing: 4
                                    Layout.fillWidth: true

                                    RowLayout {
                                        spacing: 6
                                        Button {
                                            text: pubWin.customEpisodeCoverPath === ""
                                                ? qsTr("Seleccionar portada…")
                                                : qsTr("Cambiar portada…")
                                            leftPadding: 12; rightPadding: 12; topPadding: 6; bottomPadding: 6
                                            onClicked: customCoverPicker.open()
                                        }
                                        Button {
                                            text: qsTr("Quitar")
                                            leftPadding: 12; rightPadding: 12; topPadding: 6; bottomPadding: 6
                                            visible: pubWin.customEpisodeCoverPath !== ""
                                            onClicked: pubWin.customEpisodeCoverPath = ""
                                        }
                                    }
                                    Label {
                                        visible: pubWin.customEpisodeCoverPath !== ""
                                        text: FileHelper.fileName(pubWin.customEpisodeCoverPath)
                                        color: palette.text
                                        font.pixelSize: 11
                                        elide: Text.ElideMiddle
                                        Layout.maximumWidth: 160
                                    }
                                }
                            }
                        }

                        // Separador vertical
                        Rectangle {
                            Layout.fillHeight: true
                            Layout.minimumHeight: 70
                            Layout.preferredWidth: 1
                            color: palette.mid
                        }

                        // Columna derecha: Adjuntos detectados
                        ColumnLayout {
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            Layout.alignment: Qt.AlignTop
                            spacing: 8

                            Label {
                                text: qsTr("Adjuntos detectados")
                                color: palette.text
                                font.bold: true
                            }

                            ColumnLayout {
                                spacing: 4
                                Layout.fillWidth: true

                                RowLayout {
                                    spacing: 6
                                    readonly property bool hasEditor: ChapterModel.count > 0
                                    readonly property bool hasJson: !hasEditor && pubWin.customChapters.length > 0
                                    readonly property bool hasAny: hasEditor || hasJson
                                    Text {
                                        text: parent.hasAny ? "✓" : "—"
                                        color: parent.hasAny ? "#2ecc71" : palette.placeholderText
                                        font.bold: true; font.pixelSize: 13
                                    }
                                    Label {
                                        color: palette.text
                                        font.pixelSize: 11
                                        text: parent.hasEditor
                                            ? qsTr("%1 capítulos (con imágenes locales se suben al servidor)").arg(ChapterModel.count)
                                            : (parent.hasJson
                                                ? qsTr("%1 capítulos (JSON: %2)").arg(pubWin.customChapters.length).arg(FileHelper.fileName(pubWin.customChaptersPath))
                                                : qsTr("Sin capítulos"))
                                        elide: Text.ElideRight
                                        Layout.fillWidth: true
                                    }
                                }
                                Label {
                                    visible: ChapterModel.count === 0 && pubWin.chaptersJsonError !== ""
                                    text: pubWin.chaptersJsonError
                                    color: "#e74c3c"
                                    font.pixelSize: 10
                                    wrapMode: Text.WordWrap
                                    Layout.fillWidth: true
                                }
                                RowLayout {
                                    spacing: 6
                                    readonly property bool hasManual: pubWin.transcriptPath !== ""
                                    readonly property bool hasWhisper: !hasManual && pubWin.whisperActive && pubWin._detectedWhisperTrack >= 0
                                    readonly property bool hasAny: hasManual || hasWhisper
                                    Text {
                                        text: parent.hasAny ? "✓" : "—"
                                        color: parent.hasAny ? "#2ecc71" : palette.placeholderText
                                        font.bold: true; font.pixelSize: 13
                                    }
                                    Label {
                                        color: palette.text
                                        font.pixelSize: 11
                                        text: parent.hasManual
                                            ? qsTr("Transcripción adjunta: %1").arg(FileHelper.fileName(pubWin.transcriptPath))
                                            : (parent.hasWhisper
                                                ? qsTr("Transcripción detectada (Whisper)")
                                                : qsTr("Sin transcripción"))
                                        elide: Text.ElideMiddle
                                        Layout.maximumWidth: 180
                                    }
                                }
                            }

                            ColumnLayout {
                                spacing: 6
                                Layout.fillWidth: true

                                Button {
                                    visible: ChapterModel.count === 0
                                    text: pubWin.customChapters.length === 0
                                        ? qsTr("Adjuntar capítulos (JSON)…")
                                        : qsTr("Cambiar capítulos (JSON)…")
                                    leftPadding: 12; rightPadding: 12; topPadding: 5; bottomPadding: 5
                                    onClicked: chaptersJsonPicker.open()
                                }

                                Button {
                                    text: pubWin.transcriptPath === ""
                                        ? qsTr("Adjuntar transcripción…")
                                        : qsTr("Cambiar transcripción…")
                                    leftPadding: 12; rightPadding: 12; topPadding: 5; bottomPadding: 5
                                    onClicked: transcriptPicker.open()
                                }
                            }
                        }
                    }

                    QtObject {
                        id: customCoverPicker
                        function open() {
                            const path = FileHelper.getOpenFileName(
                                qsTr("Seleccionar portada del episodio"),
                                FileHelper.homeDir() + "/Pictures",
                                "Im\u00e1genes (*.jpg *.jpeg *.png *.webp)"
                            )
                            if (path !== "") {
                                pubWin.customEpisodeCoverPath = path
                            }
                        }
                    }

                    QtObject {
                        id: chaptersJsonPicker
                        function open() {
                            const path = FileHelper.getOpenFileName(
                                qsTr("Seleccionar JSON de capítulos"),
                                FileHelper.homeDir() + "/Documents",
                                "JSON (*.json)"
                            )
                            if (path !== "") {
                                pubWin.loadChaptersJson(path)
                            }
                        }
                    }

                    QtObject {
                        id: transcriptPicker
                        function open() {
                            const path = FileHelper.getOpenFileName(
                                qsTr("Seleccionar transcripción"),
                                FileHelper.homeDir() + "/Documents",
                                "Subt\u00edtulos (*.srt *.vtt)"
                            )
                            if (path !== "") {
                                pubWin.transcriptPath = path
                            }
                        }
                    }
                }
            }
        }
    }

    // ── Pantalla de progreso ────────────────────────────────────────
    Component {
        id: progressPage
        Item {
            ColumnLayout {
                anchors.centerIn: parent
                width: 460
                spacing: 14

                Label {
                    text: pubWin._publishing
                        ? qsTr("Publicando episodio…")
                        : (pubWin._errorMsg !== ""
                            ? qsTr("Error al publicar")
                            : qsTr("Publicado correctamente"))
                    color: pubWin._errorMsg !== "" ? "#e74c3c" : palette.text
                    font.pixelSize: 18; font.bold: true
                    Layout.alignment: Qt.AlignHCenter
                }
                Label {
                    text: pubWin._statusMsg
                    color: palette.placeholderText
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                }
                ProgressBar {
                    Layout.fillWidth: true
                    from: 0; to: 100
                    value: pubWin._progress
                    visible: pubWin._publishing
                }
                Label {
                    visible: pubWin._errorMsg !== ""
                    text: pubWin._errorMsg
                    color: "#e74c3c"
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                Label {
                    visible: pubWin._episodeUrl !== "" && !pubWin._publishing
                    text: qsTr("Disponible en: %1").arg(pubWin._episodeUrl)
                    color: palette.text
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                }
                Item { Layout.preferredHeight: 8 }
                Button {
                    Layout.alignment: Qt.AlignHCenter
                    text: pubWin._publishing ? qsTr("Cancelar") : qsTr("Cerrar")
                    leftPadding: 14; rightPadding: 14; topPadding: 6; bottomPadding: 6
                    onClicked: pubWin.close()
                }
            }
        }
    }

    // ── Footer con acción principal (solo en formPage) ───────────────
    ToolBar {
        id: pubFooter
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        implicitHeight: 56
        visible: pubStack.currentItem && pubStack.currentItem.objectName === "publishFormPage"
              && !pubWin._publishing
              && pubWin._errorMsg === ""
              && pubWin._episodeUrl === ""
              && KutPod.loggedIn
        
        RowLayout {
            anchors.fill: parent
            anchors.margins: 8
            
            Item { Layout.fillWidth: true } // spacer
            
            Button {
                text: qsTr("Cancelar")
                leftPadding: 14; rightPadding: 14; topPadding: 6; bottomPadding: 6
                onClicked: pubWin.close()
            }
            Button {
                text: pubWin.editMode ? qsTr("Guardar Cambios") : qsTr("Publicar")
                highlighted: true
                leftPadding: 16; rightPadding: 16; topPadding: 7; bottomPadding: 7
                enabled: true
                onClicked: pubWin._startPublish()
            }
        }
    }

    // ── Acción: exportar a temp y subir ─────────────────────────────
    // Datos del formulario capturados antes de lanzar la exportación,
    // para usarlos cuando exportFinished llegue.
    property var _pendingPayload: null

    function _startPublish() {
        const form = pubStack.currentItem
        if (!form) return

        // Resolución tardía: si _selectedPodcastId sigue vacío,
        // intentar resolver ahora desde el nombre del campo.
        if (_selectedPodcastId === "") {
            _resolveFromProject()
        }
        if (_selectedPodcastId === "") {
            // Último intento: buscar por nombre en el campo de podcast
            var pName = _readField("podcastField").trim()
            var normPName = _normalizeName(pName)
            var pods = KutPod.podcasts
            if (pods && pName) {
                for (var i = 0; i < pods.length; i++) {
                    var p = pods[i]
                    var normN = _normalizeName(p.name || p.title)
                    var normS = _normalizeName(p.slug)
                    if (normN === normPName || normS === normPName ||
                        normN.indexOf(normPName) !== -1 || normPName.indexOf(normN) !== -1 ||
                        normS.indexOf(normPName) !== -1 || normPName.indexOf(normS) !== -1) {
                        _selectedPodcastId = String(p.id)
                        _selectedPodcastName = p.name || p.title || ""
                        break
                    }
                }
            }
        }
        if (_selectedPodcastId === "") {
            _errorMsg = qsTr("Selecciona un podcast destino primero.")
            pubStack.replace(progressPage)
            return
        }
        const titleVal   = _readField("titleField")
        const descVal    = _readField("descField")
        const epVal      = _readNumberField("epField")
        const seasonVal  = _readNumberField("seasonField")
        const epTypeVal  = _readComboValueField("epTypeCombo")
        const authorVal  = _readField("authorField")
        const scheduleRaw = _readCheckField("scheduleCheck") ? _readField("scheduleField") : ""
        // Normalizar a ISO 8601 con offset de timezone del sistema.
        // Así el servidor sabe exactamente qué hora local quiso el usuario.
        // Ejemplo: "2026-05-21 00:30" → "2026-05-21T00:30:00-05:00"
        var scheduleVal = ""
        if (scheduleRaw.trim() !== "") {
            var s = scheduleRaw.trim().replace(" ", "T")
            if (s.length === 16) s += ":00"  // añadir segundos si faltan
            // Adjuntar offset de timezone del sistema
            var now = new Date()
            var offsetMin = -now.getTimezoneOffset()  // JS devuelve inverso
            var sign = offsetMin >= 0 ? "+" : "-"
            var oh = Math.floor(Math.abs(offsetMin) / 60)
            var om = Math.abs(offsetMin) % 60
            var tz = sign + (oh < 10 ? "0" : "") + oh + ":" + (om < 10 ? "0" : "") + om
            scheduleVal = s + tz
        }

        if (!titleVal || titleVal.trim() === "") {
            _errorMsg = qsTr("Falta el título del episodio.")
            pubStack.replace(progressPage)
            return
        }

        _publishing = true
        _progress = 0
        _statusMsg = qsTr("Exportando MP3 con capítulos…")
        pubStack.replace(progressPage)

        // Ruta de export temporal
        const home = FileHelper.homeDir()
        const tmpDir = home + "/.cache/kut/publish"
        FileHelper.ensureDir(tmpDir)
        const safeTitle = titleVal.replace(/[\/\\:*?"<>|]/g, "_")
        _tmpExportPath = tmpDir + "/" + safeTitle + ".mp3"

        // Metadata para el export (igual que ExportDialog)
        const metadata = {
            title:       titleVal,
            artist:      authorVal,
            album:       _selectedPodcastName,
            comment:     descVal,
            track:       epVal,
            disc:        seasonVal,
            podcaster:   authorVal,
            description: descVal,
            episode:     epVal,
            season:      seasonVal
        }
        if (pubWin.customEpisodeCoverPath !== "") {
            metadata.coverPath = pubWin.customEpisodeCoverPath
        }

        const opts = {
            format:        "mp3",
            mp3Encoder:    "auto",
            sampleRate:    pubWin.prefSampleRate,
            normalizeLUFS: pubWin.normalizeLUFS,
            metadata:      metadata
        }

        // Capítulos con paths absolutos para img (editor o JSON externo)
        const chapters = []
        if (ChapterModel.count > 0) {
            const chaptersJson = ChapterModel.toJson()
            for (let i = 0; i < chaptersJson.length; i++) {
                const c = chaptersJson[i]
                const localImg = ChapterModel.chapterArtwork(i)
                if (localImg && localImg !== "")
                    c.img = localImg
                chapters.push(c)
            }
        } else if (pubWin.customChapters.length > 0) {
            for (let i = 0; i < pubWin.customChapters.length; i++) {
                chapters.push(pubWin.customChapters[i])
            }
        }

        // Transcripción: archivo manual o exportación automática desde Whisper
        let effectiveTranscriptPath = pubWin.transcriptPath
        if (effectiveTranscriptPath === "" && pubWin.whisperActive && pubWin._detectedWhisperTrack >= 0) {
            const srtPath = tmpDir + "/" + safeTitle + ".srt"
            if (Transcription.exportSRT(pubWin._detectedWhisperTrack, srtPath)) {
                effectiveTranscriptPath = srtPath
            }
        }

        const durationSecs = Math.max(0, Math.round(AudioEngine.totalTime || 0))

        // Guardar el payload para usarlo en onExportFinished
        _pendingPayload = {
            title:          titleVal,
            description:    descVal,
            author:         authorVal,
            episodeNumber:  epVal,
            seasonNumber:   seasonVal,
            episodeType:    epTypeVal,
            publishAt:      scheduleVal,
            duration:       durationSecs,
            duration_secs:  durationSecs,
            audioPath:      _tmpExportPath,
            coverPath:      pubWin.customEpisodeCoverPath,
            transcriptPath: effectiveTranscriptPath,
            chapters:       chapters
        }

        if (pubWin.editMode && TrackModel.count === 0) {
            // Edit mode without audio changes
            pubWin._pendingPayload.audioPath = ""
            pubWin._statusMsg = qsTr("Guardando metadatos en KutPod…")
            KutPod.updateEpisode(pubWin._selectedPodcastId, pubWin.editEpisodeId, pubWin._pendingPayload)
            pubWin._pendingPayload = null
        } else {
            const ok = ExportManager.exportWithOptions(_tmpExportPath, opts)
            if (!ok) {
                _publishing = false
                _pendingPayload = null
                _errorMsg = qsTr("No se pudo exportar: %1").arg(ExportManager.lastError())
                return
            }
        }
    }

    function _readField(objectName) {
        // Recorre el árbol del formPage para encontrar el TextField/TextArea por objectName
        const form = pubStack.currentItem
        if (!form) return ""
        // Buscar recursivamente
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            // Si no tiene objectName, intentar por id directamente con findChild no existe.
            // Recurrir a children + visibleChildren.
            const c = node.children || []
            for (let i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        return t ? t.text : ""
    }

    function _readComboValueField(objectName) {
        const form = pubStack.currentItem
        if (!form) return "full"
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (let i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        return t ? t.currentValue : "full"
    }

    function _readNumberField(objectName) {
        const form = pubStack.currentItem
        if (!form) return 0
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (let i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        return t ? t.value : 0
    }

    function _readCheckField(objectName) {
        const form = pubStack.currentItem
        if (!form) return false
        function find(node) {
            if (!node) return null
            if (node.objectName === objectName) return node
            const c = node.children || []
            for (let i = 0; i < c.length; i++) {
                const f = find(c[i])
                if (f) return f
            }
            return null
        }
        const t = find(form)
        return t ? t.checked : false
    }

    // ── Conexiones del ExportManager (esperar fin de export) ─────────
    Connections {
        target: ExportManager
        function onExportFinished(success, filePath, errorMessage) {
            if (!pubWin._publishing || !pubWin._pendingPayload) return
            if (!success) {
                pubWin._publishing = false
                pubWin._errorMsg = qsTr("Error al exportar: %1").arg(errorMessage)
                pubWin._pendingPayload = null
                return
            }
            pubWin._statusMsg = qsTr("Subiendo a KutPod…")
            if (pubWin.editMode) {
                KutPod.updateEpisode(pubWin._selectedPodcastId, pubWin.editEpisodeId, pubWin._pendingPayload)
            } else {
                KutPod.publishEpisode(pubWin._selectedPodcastId, pubWin._pendingPayload)
            }
            pubWin._pendingPayload = null
        }
    }

    // ── Conexiones del cliente ──────────────────────────────────────
    Connections {
        target: KutPod
        function onPublishProgress(percent) { pubWin._progress = percent }
        function onPublishFinished(success, url, err) {
            if (pubWin.editMode) return;
            pubWin._publishing = false
            if (success) {
                pubWin._episodeUrl = url
                pubWin._statusMsg  = qsTr("Episodio publicado.")
            } else {
                pubWin._errorMsg = err
            }
        }
        function onEpisodeUpdateFinished(success, url, err) {
            if (!pubWin.editMode) return;
            pubWin._publishing = false
            if (success) {
                pubWin._episodeUrl = url
                pubWin._statusMsg  = qsTr("Episodio actualizado.")
            } else {
                pubWin._errorMsg = err
            }
        }
    }
}
