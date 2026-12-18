import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Popup {
    id: viewer
    property ConversationPane pane: app.focusedPane

    // Sender-chosen filename -> hardened, percent-encoded leaf (see
    // TimelinePane.suggestedSaveUrl).
    // Element's Download (straight to the downloads folder unless the user
    // asked to always choose), or Save as… (`ask`). app.downloads sanitizes
    // the sender's name and fixes its extension from the type.
    function saveCurrent(ask) {
        if (viewer.current === null || !app.downloads)
            return
        var key = viewer.actionKey
        if (key.length === 0)
            return
        var name = viewer.current.filename || ""
        var mime = viewer.current.mime || app.mediaBridge.cachedRasterMime(key)
        var msgtype = viewer.current.kind
                      || (viewer.current.isVideo === true ? "video" : "image")
        if (ask)
            app.downloads.saveAs(key, name, mime, msgtype)
        else
            app.downloads.download(key, name, mime, msgtype)
    }
    // Only the request this viewer started may write its result into the
    // notice; other copy requests and stale ones are ignored.
    property real pendingCopyRequestId: 0
    property real completedCopyRequestId: 0
    property bool completedCopyOk: true
    property string completedCopyMessage: ""
    property bool saveNoticeIsCopy: false
    property string ocrCopyFeedback: ""
    property string ocrRoomId: ""
    property bool currentMediaHidden: false

    function dropPendingCopy() {
        pendingCopyRequestId = 0
        if (saveNoticeIsCopy) {
            saveNotice.text = ""
            saveNoticeTimer.stop()
            saveNoticeIsCopy = false
        }
    }
    function showCopyResult(requestId, ok, message) {
        if (requestId === 0 || requestId !== pendingCopyRequestId)
            return
        pendingCopyRequestId = 0
        saveNoticeIsCopy = true
        saveNotice.text = ok ? qsTr("Copied") : message
        saveNotice.ok = ok
        saveNoticeTimer.restart()
    }
    function copyCurrent() {
        if (viewer.actionKey.length === 0 || !app.mediaBridge.supported)
            return
        // A synchronous completion (cached or unavailable) arrives before the
        // call returns its id, so keep it until the id is known.
        pendingCopyRequestId = 0
        completedCopyRequestId = 0
        var requestId = app.copyImageToClipboard(viewer.actionKey)
        pendingCopyRequestId = requestId
        if (requestId !== 0 && completedCopyRequestId === requestId)
            showCopyResult(requestId, completedCopyOk, completedCopyMessage)
    }
    function dropOcrFeedback() {
        ocrCopyFeedback = ""
        ocrCopyTimer.stop()
    }
    function refreshCurrentMediaHidden() {
        if (typeof app === "undefined" || !app || !app.mediaVisibility) {
            currentMediaHidden = false
            return
        }
        currentMediaHidden = mediaVisibilityKey.length > 0
                              && app.mediaVisibility.isHidden(mediaVisibilityKey)
    }
    function extractText() {
        if (!ocrActionAvailable || !currentImageReady)
            return
        var eventId = currentEventId
        var roomId = ocrRoomId
        var source = currentImageSource
        if (eventId.length === 0 || roomId.length === 0
                || source !== loadedImageSource)
            return
        ocrCopyFeedback = ""
        ai.runForEvent("ocr", roomId, eventId, ({ revealed: true }))
    }
    function copyOcrText() {
        if (!currentOcrDone || !ocrActionAvailable)
            return
        var text = currentOcrState.text || ""
        if (text.length === 0)
            return
        var helper = Qt.createQmlObject(
                    "import QtQuick; TextEdit { visible: false; textFormat: TextEdit.PlainText }",
                    viewer)
        helper.text = text
        helper.selectAll()
        helper.copy()
        helper.destroy()
        ocrCopyFeedback = qsTr("Copied")
        ocrCopyTimer.restart()
    }
    objectName: "imageViewerOverlay"
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: parent ? parent.width : 800
    height: parent ? parent.height : 600
    modal: true
    padding: 0
    // A Popup doesn't take focus unless asked; without this every key binding,
    // including Escape via the close policy, is dead.
    focus: true
    closePolicy: Popup.CloseOnEscape

    property var entries: []
    property int currentIndex: -1
    // openFor() fetches only a window around the clicked picture; the strip
    // and navigation extend it when the user reaches an edge.
    property bool windowed: false
    property int windowFirst: 0
    property int windowLast: -1
    property int windowTotal: 0
    readonly property int windowRadius: 40
    readonly property int totalEntries: windowed ? windowTotal : entries.length
    // A Media-tab entry carries its sender's id: re-read the name when the
    // room's members arrive after the viewer opened.
    readonly property string currentSender: {
        if (current === null)
            return ""
        var history = app.mediaHistory
        var id = current.senderId || ""
        if (id.length > 0 && history && history.sendersRevision >= 0)
            return history.senderName(id)
        return current.sender || ""
    }
    readonly property var current:
        (currentIndex >= 0 && currentIndex < entries.length)
        ? entries[currentIndex] : null
    readonly property int currentOrdinal:
        (current !== null && current.imageIndex !== undefined)
        ? current.imageIndex : currentIndex

    readonly property string currentEventId:
        current !== null ? (current.eventId || "") : ""
    // The URL or bridge path the viewer is displaying; metadata alone is not
    // proof that this source reached the screen.
    readonly property string currentImageSource:
        current === null ? ""
        : (animatedSource.length > 0 && animateGifs ? animatedSource
           : usesBridge ? bridgeSource
           : String(current.httpUrl || ""))
    readonly property string loadedImageSource: {
        if (animatedImage.visible && animatedImage.status === Image.Ready)
            return animatedImage.source.toString()
        if (staticImage.visible && staticImage.status === Image.Ready)
            return staticImage.source.toString()
        return ""
    }
    readonly property string mediaVisibilityKey:
        current === null ? ""
        : ((current.mediaKey || "").length > 0
           ? current.mediaKey : currentEventId)
    onMediaVisibilityKeyChanged: refreshCurrentMediaHidden()

    property real zoom: 1.0
    readonly property real minZoom: 0.1
    readonly property real maxZoom: 10.0
    readonly property string currentLinkUrl:
        current !== null ? (current.linkUrl || "") : ""
    readonly property bool currentLinkIsMxc:
        currentLinkUrl.indexOf("mxc://") === 0
    property real baseWidth: 0
    property real baseHeight: 0
    property real naturalWidth: 0
    property real naturalHeight: 0
    readonly property real actualSizeZoom:
        (baseWidth > 0 && naturalWidth > 0) ? naturalWidth / baseWidth : 1.0
    readonly property int percentZoom:
        baseWidth > 0 && naturalWidth > 0
        ? Math.round(zoom * baseWidth / naturalWidth * 100)
        : Math.round(zoom * 100)

    readonly property string currentMxc: current !== null ? (current.mxc || "") : ""
    // What Copy and Save hand the bridge: a timeline media key, or a picture's mxc.
    readonly property string actionKey:
        current !== null ? (current.mediaKey || currentMxc) : ""
    readonly property bool usesBridge:
        current !== null && (current.mediaKey.length > 0 || currentMxc.length > 0)
        && app.mediaBridge.supported
    // "mxc:0:" is MediaBridge's key for wideImageSource (full-size mxc content).
    readonly property string bridgeCacheKey:
        currentMxc.length > 0 ? ("mxc:0:" + currentMxc)
        : current !== null ? ("full:" + current.mediaKey) : ""
    property string bridgeSource: ""
    // The row's thumbnail, shown until the full image is ready.
    property string placeholderSource: ""
    readonly property bool showingPlaceholder:
        usesBridge && bridgeSource === "" && placeholderSource !== ""
    property string animatedSource: ""
    property bool bridgeFailed: false
    // Over the decode budget: never handed to the Image, so Download is what remains.
    readonly property bool tooLarge:
        bridgeSource !== "" && app.mediaBridge.cachedImageTooLarge(bridgeSource)
    readonly property string currentMime:
        current !== null ? (current.mime || "").toLowerCase() : ""
    readonly property bool maybeAnimated:
        current !== null && (currentMime === "" || currentMime === "image/gif"
                             || currentMime === "image/webp")
    // The viewer is explicit intent: animations play unless Animated images is
    // Don't play (MotionPolicy), Reduce motion and Play on hover included.
    readonly property bool animateGifs: MotionPolicy.allowed
    readonly property bool solidBackground: app.settings.imageViewerBlackBackground
    // Opt-in measurement on the same switch as the timeline scroll trace.
    readonly property bool traceOn: {
        var p = viewer.pane
        return !!p && p.timelineScroll !== undefined && !!p.timelineScroll
               && p.timelineScroll.scrollTraceEnabled
    }
    property double traceStartMs: 0
    property bool tracePlaceholderShown: false
    property bool traceFullShown: false
    function traceMark(phase, details) {
        if (!traceOn)
            return
        console.log("image-viewer-phase phase=" + phase
                    + " elapsed_ms=" + (Date.now() - traceStartMs)
                    + (details ? (" " + details) : ""))
    }

    readonly property var ai: (typeof app !== "undefined" && app) ? app.ai : null
    readonly property int aiRevision: ai !== null ? ai.revision : -1
    readonly property bool collapseEmbedsSetting:
        typeof app !== "undefined" && app && app.settings
        && app.settings.collapseEmbeds === true
    readonly property bool currentSpoilerCovered: coveredSpoiler(current)
    // A source is actionable only after the viewer rendered THIS entry, not
    // merely because the entry carries media metadata.
    readonly property bool currentImageReady:
        opened && loadedImageSource.length > 0
        && loadedImageSource === currentImageSource
        && !bridgeFailed && !tooLarge
    // Read aiRevision so a capability/model or result change re-evaluates it.
    readonly property bool ocrActionAvailable:
        ai !== null && aiRevision >= 0
        && currentEventId.length > 0
        && !currentSpoilerCovered
        && !currentMediaHidden
        && !collapseEmbedsSetting
        && currentImageReady
        && ocrRoomId.length > 0 && pane && pane.roomId === ocrRoomId
        && ai.canRun("ocr", ocrRoomId, currentEventId)
    readonly property var currentOcrState: {
        var revision = aiRevision
        if (revision < 0 || currentEventId.length === 0)
            return ({ state: "none", text: "" })
        return ai.result(currentEventId, "ocr")
    }
    readonly property bool currentOcrDone:
        currentOcrState.state === "done"
        && (currentOcrState.text || "").length > 0
    readonly property string ocrNoticeText:
        ocrCopyFeedback.length > 0 ? ocrCopyFeedback
        : (currentOcrDone && ocrActionAvailable
           ? qsTr("Text extracted — shown under the message") : "")

    function coveredSpoiler(entry) {
        return !!entry && entry.spoiler === true
               && !SpoilerState.isRevealed(entry.eventId || "")
    }

    function openAt(list, index) {
        if (!list || index < 0 || index >= list.length)
            return
        var shown = []
        var at = -1
        for (var i = 0; i < list.length; ++i) {
            if (coveredSpoiler(list[i]))
                continue
            if (i === index)
                at = shown.length
            shown.push(list[i])
        }
        if (at < 0)
            return
        windowed = false
        windowFirst = 0
        windowLast = shown.length - 1
        windowTotal = shown.length
        ocrRoomId = pane ? pane.roomId : ""
        entries = shown
        currentIndex = at
        viewer.dropPendingCopy()
        viewer.dropOcrFeedback()
        viewer.refreshCurrentMediaHidden()
        resetView()
        open()
        loadCurrent()
    }

    function applyImageWindow(win) {
        windowFirst = win.first
        windowLast = win.last
        windowTotal = win.total
        var shown = []
        for (var i = 0; i < win.entries.length; ++i) {
            if (coveredSpoiler(win.entries[i]))
                continue
            shown.push(win.entries[i])
        }
        entries = shown
    }
    function loadImageWindow(index) {
        if (!pane || !pane.timeline)
            return false
        var win = pane.timeline.imageWindow(index, windowRadius)
        if (!win || !win.entries)
            return false
        applyImageWindow(win)
        return true
    }
    // Opening locates the clicked image and builds its window in one pass.
    function loadImageWindowFor(mediaKey, httpUrl) {
        if (!pane || !pane.timeline)
            return -1
        var win = pane.timeline.imageWindowFor(mediaKey, httpUrl, windowRadius)
        if (!win || win.index === undefined || win.index < 0)
            return -1
        applyImageWindow(win)
        return win.index
    }
    function localForGlobal(globalIndex) {
        for (var i = 0; i < entries.length; ++i) {
            if (entries[i].imageIndex === globalIndex)
                return i
        }
        return -1
    }
    // The next covered-spoiler-free image index in `direction`, extending the
    // window when the walk leaves it.
    function nextShownGlobal(from, direction) {
        var g = from
        for (var guard = 0; guard < windowTotal; ++guard) {
            g += direction
            if (g < 0 || g >= windowTotal)
                return -1
            if (localForGlobal(g) >= 0)
                return g
            if (g < windowFirst || g > windowLast) {
                if (!loadImageWindow(g))
                    return -1
                if (localForGlobal(g) >= 0)
                    return g
            }
        }
        return -1
    }
    function showGlobal(globalIndex) {
        if (globalIndex < 0 || globalIndex >= windowTotal)
            return
        var local = localForGlobal(globalIndex)
        if (local < 0) {
            if (!loadImageWindow(globalIndex))
                return
            local = localForGlobal(globalIndex)
            if (local < 0)
                return
        }
        if (current !== null && current.imageIndex === globalIndex)
            return
        currentIndex = local
        viewer.dropPendingCopy()
        viewer.dropOcrFeedback()
        viewer.refreshCurrentMediaHidden()
        resetView()
        loadCurrent()
    }
    function step(delta) {
        if (entries.length === 0)
            return
        if (!windowed) {
            showAt(Math.max(0, Math.min(entries.length - 1, currentIndex + delta)))
            return
        }
        var g = entries[currentIndex] ? entries[currentIndex].imageIndex : -1
        if (g < 0)
            return
        var direction = delta < 0 ? -1 : 1
        for (var i = 0; i < Math.abs(delta); ++i) {
            var next = nextShownGlobal(g, direction)
            if (next < 0)
                break
            g = next
        }
        showGlobal(g)
    }
    function goToBoundary(start) {
        if (!windowed) {
            showAt(start ? 0 : entries.length - 1)
            return
        }
        if (windowTotal === 0)
            return
        var g = start ? 0 : windowTotal - 1
        if (!loadImageWindow(g))
            return
        if (localForGlobal(g) < 0)
            g = nextShownGlobal(g, start ? 1 : -1)
        if (g >= 0)
            showGlobal(g)
    }

    function openFor(mediaKey, httpUrl) {
        traceStartMs = Date.now()
        viewer.tracePlaceholderShown = false
        viewer.traceFullShown = false
        if (mediaKey.indexOf("link:") === 0) {
            var entry = app.linkPreviews.viewerEntry(mediaKey)
            if (!entry || !entry.url)
                return
            openAt([{
                "row": -1,
                "mediaKey": mediaKey,
                "filename": entry.fileName || entry.host || "",
                "kind": "image",
                "sender": "",
                "timestamp": undefined,
                "mime": entry.mime || "",
                "httpUrl": "",
                "linkUrl": entry.url,
                "linkHost": entry.host || "",
                "isImage": true,
                "isVideo": false,
                "isVisual": true,
                "thumbAvailable": false,
                "size": 0
            }], 0)
            return
        }
        if (!pane || !pane.timeline)
            return
        var found = loadImageWindowFor(mediaKey,
                                       httpUrl ? httpUrl.toString() : "")
        if (found < 0) {
            if (mediaKey.length === 0 && !httpUrl)
                return
            openAt([{
                "row": -1,
                "mediaKey": mediaKey,
                "filename": "",
                "kind": "image",
                "sender": "",
                "timestamp": undefined,
                "mime": "",
                "httpUrl": httpUrl ? httpUrl : "",
                "isImage": true,
                "isVideo": false,
                "isVisual": true,
                "thumbAvailable": false,
                "size": 0
            }], 0)
            return
        }
        var at = localForGlobal(found)
        if (at < 0)
            return
        viewer.windowed = true
        ocrRoomId = pane.roomId
        currentIndex = at
        viewer.traceMark("entries-ready",
                         "entries=" + entries.length + " total=" + windowTotal)
        viewer.dropPendingCopy()
        viewer.dropOcrFeedback()
        viewer.refreshCurrentMediaHidden()
        resetView()
        open()
        loadCurrent()
        viewer.traceMark("opened")
    }

    function openArtwork(source, title) {
        if (!source || String(source).length === 0)
            return
        openAt([{
            "row": -1,
            "mediaKey": "",
            "filename": title || "",
            "kind": "image",
            "sender": "",
            "timestamp": undefined,
            "mime": "",
            "httpUrl": source,
            "isImage": true,
            "isVideo": false,
            "isVisual": true,
            "thumbAvailable": false,
            "size": 0
        }], 0)
    }

    // A room, space or user picture: full-size content of its mxc, still
    // through the bridge.
    function openMxc(mxc, title) {
        if (!mxc || mxc.indexOf("mxc://") !== 0)
            return
        openAt([{
            "row": -1,
            "mediaKey": "",
            "mxc": mxc,
            "filename": title || "",
            "kind": "image",
            "sender": "",
            "timestamp": undefined,
            "mime": "",
            "httpUrl": "",
            "isImage": true,
            "isVideo": false,
            "isVisual": true,
            "thumbAvailable": false,
            "size": 0
        }], 0)
    }

    function resetView() {
        zoom = 1.0
        baseWidth = 0
        baseHeight = 0
        naturalWidth = 0
        naturalHeight = 0
        bridgeSource = ""
        placeholderSource = ""
        animatedSource = ""
        bridgeFailed = false
        tracePlaceholderShown = false
        traceFullShown = false
    }

    function loadCurrent() {
        if (!usesBridge || current === null)
            return
        bridgeFailed = false
        if (currentMxc.length > 0) {
            bridgeSource = app.mediaBridge.wideImageSource(currentMxc)
            return
        }
        if (maybeAnimated && animateGifs)
            animatedSource = app.mediaBridge.animatedSource(current.mediaKey)
        placeholderSource = app.mediaBridge.mediaSource(current.mediaKey, "thumb")
        bridgeSource = app.mediaBridge.mediaSource(current.mediaKey, "full")
    }

    function showAt(index) {
        if (entries.length === 0)
            return
        var n = entries.length
        index = ((index % n) + n) % n
        if (windowed) {
            showGlobal(entries[index].imageIndex)
            return
        }
        if (index === currentIndex)
            return
        currentIndex = index
        viewer.dropPendingCopy()
        viewer.dropOcrFeedback()
        viewer.refreshCurrentMediaHidden()
        resetView()
        loadCurrent()
    }

    function pageStep() {
        return Math.max(1, Math.floor(thumbStrip.width / thumbStrip.cell))
    }

    function fitImage(w, h) {
        if (w <= 0 || h <= 0) return
        naturalWidth = w
        naturalHeight = h
        fitBase(w, h, false)
    }
    function fitBase(w, h, upscale) {
        var availW = viewer.width - 32
        var footer = toolbar.height + AppTheme.spacing16 + AppTheme.spacing8
                     + (viewer.totalEntries > 1
                        ? thumbStrip.height + AppTheme.spacing12 : 0)
        var availH = Math.max(120, viewer.height - 2 * Math.max(60, footer))
        var scale = Math.min(availW / w, availH / h)
        if (!upscale)
            scale = Math.min(1.0, scale)
        baseWidth = w * scale
        baseHeight = h * scale
    }
    onWidthChanged: if (opened && naturalWidth > 0) fitImage(naturalWidth, naturalHeight)
    onHeightChanged: if (opened && naturalWidth > 0) fitImage(naturalWidth, naturalHeight)

    function zoomAt(viewportPoint, newZoom) {
        newZoom = Math.min(maxZoom, Math.max(minZoom, newZoom))
        if (baseWidth <= 0 || newZoom === zoom) {
            zoom = newZoom
            return
        }
        var z0 = zoom
        var img0w = baseWidth * z0
        var img0h = baseHeight * z0
        var off0x = Math.max(0, (flick.width - img0w) / 2)
        var off0y = Math.max(0, (flick.height - img0h) / 2)
        var ux = (flick.contentX + viewportPoint.x - off0x) / z0
        var uy = (flick.contentY + viewportPoint.y - off0y) / z0
        zoom = newZoom
        var img1w = baseWidth * newZoom
        var img1h = baseHeight * newZoom
        var off1x = Math.max(0, (flick.width - img1w) / 2)
        var off1y = Math.max(0, (flick.height - img1h) / 2)
        var holderW = Math.max(flick.width, img1w)
        var holderH = Math.max(flick.height, img1h)
        flick.contentX = Math.max(0, Math.min(holderW - flick.width,
            off1x + ux * newZoom - viewportPoint.x))
        flick.contentY = Math.max(0, Math.min(holderH - flick.height,
            off1y + uy * newZoom - viewportPoint.y))
    }
    // The wheel and pinch never zoom out past fit; the buttons and keys still can.
    function gestureZoomAt(viewportPoint, factor) {
        var z = zoom * factor
        if (factor < 1)
            z = Math.max(z, Math.min(1.0, zoom))
        zoomAt(viewportPoint, Math.abs(z - 1.0) < 0.001 ? 1.0 : z)
    }
    function zoomStep(factor) {
        zoomAt(Qt.point(flick.width / 2, flick.height / 2), zoom * factor)
    }
    function fitView() { zoomAt(Qt.point(flick.width / 2, flick.height / 2), 1.0) }
    function actualSize(point) {
        zoomAt(point !== undefined ? point
                                   : Qt.point(flick.width / 2, flick.height / 2),
               actualSizeZoom)
    }

    readonly property real clickZoom: 2.5
    readonly property bool zoomedIn: zoom > 1.0 + 0.001

    function toggleZoomAt(viewportPoint) {
        if (zoomedIn)
            zoomAt(viewportPoint, 1.0)
        else
            zoomAt(viewportPoint, clickZoom)
    }

    onOpened: {
        viewer.dropPendingCopy()
        viewer.dropOcrFeedback()
        viewer.refreshCurrentMediaHidden()
        if (viewer.usesBridge && viewer.bridgeSource === "")
            viewer.loadCurrent()
    }
    onClosed: {
        viewer.dropPendingCopy()
        viewer.dropOcrFeedback()
    }

    Connections {
        target: app.mediaBridge
        enabled: viewer.opened && viewer.usesBridge
        function onMediaCached(cacheKey) {
            if (cacheKey === viewer.bridgeCacheKey) {
                viewer.bridgeSource = app.mediaBridge.cachedSource(cacheKey)
                viewer.bridgeFailed = false
            }
            else if (viewer.placeholderSource === "" && viewer.current !== null
                     && viewer.current.mediaKey.length > 0
                     && cacheKey.endsWith(":" + viewer.current.mediaKey))
                viewer.placeholderSource =
                    app.mediaBridge.mediaSource(viewer.current.mediaKey, "thumb")
        }
        function onAnimatedMediaReady(cacheKey) {
            if (cacheKey === viewer.bridgeCacheKey && viewer.current !== null)
                viewer.animatedSource =
                    app.mediaBridge.animatedSource(viewer.current.mediaKey)
        }
        function onMediaFetchFailed(cacheKey, category) {
            // invalid_gif only refuses the animation probe; the static bytes are cached.
            if (cacheKey === viewer.bridgeCacheKey && category !== "invalid_gif")
                viewer.bridgeFailed = true
        }
        function onSaveFinished(ok, message, mediaKey) {
            if (viewer.opened && viewer.current !== null
                    && mediaKey === viewer.actionKey) {
                viewer.saveNoticeIsCopy = false
                saveNotice.text = message
                saveNotice.ok = ok
                saveNoticeTimer.restart()
            }
        }
    }

    // Not gated on usesBridge: an event may be redacted while its row is
    // listed but its bytes are still arriving.
    Connections {
        target: app.mediaBridge
        function onEventMediaInvalidated(roomId, eventId) {
            if (!viewer.opened || eventId.length === 0)
                return
            var kept = []
            var removedBefore = 0
            var removedGlobals = []
            var currentRemoved = false
            for (var i = 0; i < viewer.entries.length; ++i) {
                var entry = viewer.entries[i]
                var key = entry.mediaKey || ""
                var owned = (entry.eventId || "") === eventId
                    || key === eventId
                    || (key.length > eventId.length
                        && key.indexOf(eventId + "#") === 0)
                    || key.slice(-(6 + eventId.length)) === "#edit:" + eventId
                if (owned) {
                    if (i < viewer.currentIndex)
                        ++removedBefore
                    if (i === viewer.currentIndex)
                        currentRemoved = true
                    if (entry.imageIndex !== undefined)
                        removedGlobals.push(entry.imageIndex)
                    continue
                }
                kept.push(entry)
            }
            if (kept.length === viewer.entries.length)
                return
            if (kept.length === 0) {
                viewer.close()
                return
            }
            if (viewer.windowed && removedGlobals.length > 0) {
                for (var k = 0; k < kept.length; ++k) {
                    var keptEntry = kept[k]
                    if (keptEntry.imageIndex === undefined)
                        continue
                    var shift = 0
                    for (var g = 0; g < removedGlobals.length; ++g) {
                        if (removedGlobals[g] < keptEntry.imageIndex)
                            ++shift
                    }
                    if (shift > 0)
                        kept[k] = Object.assign({}, keptEntry,
                                                { "imageIndex": keptEntry.imageIndex - shift })
                }
                var firstShift = 0
                var lastShift = 0
                for (var r = 0; r < removedGlobals.length; ++r) {
                    if (removedGlobals[r] < viewer.windowFirst)
                        ++firstShift
                    if (removedGlobals[r] <= viewer.windowLast)
                        ++lastShift
                }
                viewer.windowFirst -= firstShift
                viewer.windowLast -= lastShift
                viewer.windowTotal = Math.max(
                    0, viewer.windowTotal - removedGlobals.length)
            }
            var index = viewer.currentIndex - removedBefore
            if (currentRemoved)
                index = Math.min(index, kept.length - 1)
            viewer.entries = kept
            viewer.currentIndex = Math.max(0, index)
            viewer.dropPendingCopy()
            viewer.resetView()
            viewer.loadCurrent()
        }
    }

    Connections {
        target: app
        function onCopyImageFinished(ok, message, requestId) {
            if (!viewer.opened)
                return
            viewer.completedCopyRequestId = requestId
            viewer.completedCopyOk = ok
            viewer.completedCopyMessage = message
            viewer.showCopyResult(requestId, ok, message)
        }
    }

    Connections {
        target: (typeof app !== "undefined" && app) ? app.mediaVisibility : null
        function onHiddenChanged(key, hidden) {
            if (key === viewer.mediaVisibilityKey)
                viewer.currentMediaHidden = hidden
        }
    }

    AppMenu {
        id: viewerMenu
        objectName: "imageViewerContextMenu"
        AppMenuItem {
            objectName: "viewerCopyImage"
            iconName: "content_copy"
            text: qsTr("Copy image")
            enabled: viewer.actionKey.length > 0 && app.mediaBridge.supported
            onTriggered: viewer.copyCurrent()
        }
        AppMenuItem {
            objectName: "viewerSaveImage"
            iconName: "download"
            text: qsTr("Save image as…")
            enabled: viewer.actionKey.length > 0 && app.mediaBridge.supported
            onTriggered: viewer.saveCurrent(true)
        }
        AppMenuItem {
            objectName: "viewerExtractText"
            iconName: "description"
            text: qsTr("Extract text")
            visible: viewer.ocrActionAvailable
            onTriggered: viewer.extractText()
        }
        AppMenuItem {
            objectName: "viewerOpenLinkInBrowser"
            iconName: "link"
            text: qsTr("Open in browser")
            visible: viewer.currentLinkUrl.length > 0 && !viewer.currentLinkIsMxc
            height: visible ? implicitHeight : 0
            onTriggered: app.media.openWebUrl(viewer.currentLinkUrl)
        }
        AppMenuSeparator {}
        AppMenuItem {
            iconName: "close"
            text: qsTr("Close")
            onTriggered: viewer.close()
        }
    }

    background: Rectangle {
        color: viewer.solidBackground ? "#000000" : AppTheme.scrimSurface
    }

    contentItem: FocusScope {
        focus: true
        Keys.onLeftPressed: viewer.step(-1)
        Keys.onRightPressed: viewer.step(1)
        Keys.onPressed: (event) => {
            if (event.key === Qt.Key_Down || event.key === Qt.Key_Space) {
                viewer.step(1)
                event.accepted = true
            } else if (event.key === Qt.Key_Up) {
                viewer.step(-1)
                event.accepted = true
            } else if (event.key === Qt.Key_Plus || event.key === Qt.Key_Equal) {
                viewer.zoomStep(1.2)
                event.accepted = true
            } else if (event.key === Qt.Key_Minus) {
                viewer.zoomStep(1 / 1.2)
                event.accepted = true
            } else if (event.key === Qt.Key_0) {
                viewer.actualSize()
                event.accepted = true
            } else if (event.key === Qt.Key_F) {
                viewer.fitView()
                event.accepted = true
            } else if (event.key === Qt.Key_C
                       && (event.modifiers & Qt.ControlModifier)) {
                viewer.copyCurrent()
                event.accepted = true
            } else if (event.key === Qt.Key_Home) {
                viewer.goToBoundary(true)
                event.accepted = true
            } else if (event.key === Qt.Key_End) {
                viewer.goToBoundary(false)
                event.accepted = true
            } else if (event.key === Qt.Key_PageDown) {
                viewer.step(viewer.pageStep())
                event.accepted = true
            } else if (event.key === Qt.Key_PageUp) {
                viewer.step(-viewer.pageStep())
                event.accepted = true
            } else if (event.key === Qt.Key_Menu
                       || (event.key === Qt.Key_F10
                           && (event.modifiers & Qt.ShiftModifier))) {
                viewerMenu.popup(Overlay.overlay,
                                 viewer.width / 2, viewer.height / 2)
                event.accepted = true
            }
        }

        TapHandler {
            onTapped: viewer.close()
        }

        QtObject {
            id: chrome
            readonly property bool shown:
                !viewer.zoomedIn
                || AppTheme.reducedMotion
                || toolbarHover.hovered
                || viewer.bridgeFailed
        }

        Item {
            anchors.fill: parent

            Flickable {
                id: flick
                objectName: "imageViewerFlick"
                anchors.fill: parent
                contentWidth: imageHolder.width
                contentHeight: imageHolder.height
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                // Pan 1:1 with no inertia: a coast overshoots the detail being
                // aimed at. maximumFlickVelocity: 0 prevents flicks; the
                // deceleration kills any that start within a frame. Dragging is
                // unaffected.
                maximumFlickVelocity: 0
                flickDeceleration: 100000
                interactive: imageHolder.width > width + 0.5
                             || imageHolder.height > height + 0.5

                Item {
                    id: imageHolder
                    width: Math.max(flick.width, viewer.baseWidth * viewer.zoom)
                    height: Math.max(flick.height, viewer.baseHeight * viewer.zoom)

                    TapHandler {
                        id: imageTap
                        gesturePolicy: TapHandler.WithinBounds
                        onTapped: (eventPoint) => {
                            var iw = viewer.baseWidth * viewer.zoom
                            var ih = viewer.baseHeight * viewer.zoom
                            var left = (imageHolder.width - iw) / 2
                            var top = (imageHolder.height - ih) / 2
                            var x = eventPoint.position.x
                            var y = eventPoint.position.y
                            if (iw <= 0 || ih <= 0
                                    || x < left || x > left + iw
                                    || y < top || y > top + ih) {
                                viewer.close()
                                return
                            }
                            // Double click: a single click starts a drag as often
                            // as not, and zooming on it threw the reader out.
                            if (imageTap.tapCount % 2 !== 0)
                                return
                            var p = imageHolder.mapToItem(flick, x, y)
                            viewer.toggleZoomAt(Qt.point(p.x, p.y))
                        }
                    }
                    TapHandler {
                        acceptedButtons: Qt.RightButton
                        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                        gesturePolicy: TapHandler.WithinBounds
                        onTapped: (eventPoint) => {
                            var p = imageHolder.mapToItem(
                                Overlay.overlay,
                                eventPoint.position.x, eventPoint.position.y)
                            viewerMenu.popup(Overlay.overlay, p.x, p.y)
                        }
                    }
                    HoverHandler {
                        cursorShape: flick.interactive
                                     ? (flick.dragging ? Qt.ClosedHandCursor
                                                       : Qt.OpenHandCursor)
                                     : Qt.ArrowCursor
                    }

                    Image {
                        id: staticImage
                        objectName: "viewerStaticImage"
                        visible: !animatedImage.visible
                        anchors.centerIn: parent
                        width: viewer.baseWidth * viewer.zoom
                        height: viewer.baseHeight * viewer.zoom
                        fillMode: Image.PreserveAspectFit
                        smooth: true
                        mipmap: true
                        asynchronous: true
                        cache: false
                        source: visible && !viewer.tooLarge
                                ? (viewer.usesBridge
                                   ? (viewer.bridgeSource !== ""
                                      ? viewer.bridgeSource : viewer.placeholderSource)
                                   : (viewer.current !== null
                                      ? viewer.current.httpUrl : ""))
                                : ""
                        onStatusChanged: {
                            if (status !== Image.Ready)
                                return
                            if (viewer.showingPlaceholder) {
                                if (!viewer.tracePlaceholderShown) {
                                    viewer.tracePlaceholderShown = true
                                    viewer.traceMark("first-frame-thumbnail")
                                }
                                if (viewer.baseWidth === 0)
                                    viewer.fitBase(implicitWidth, implicitHeight, true)
                            } else {
                                if (!viewer.traceFullShown) {
                                    viewer.traceFullShown = true
                                    viewer.traceMark("full-image")
                                }
                                if (viewer.naturalWidth === 0)
                                    viewer.fitImage(implicitWidth, implicitHeight)
                            }
                        }
                    }
                    AnimatedImage {
                        id: animatedImage
                        visible: viewer.animateGifs
                                 && viewer.animatedSource.length > 0
                                 && status === AnimatedImage.Ready
                        anchors.centerIn: parent
                        width: viewer.baseWidth * viewer.zoom
                        height: viewer.baseHeight * viewer.zoom
                        fillMode: Image.PreserveAspectFit
                        smooth: true
                        cache: false
                        playing: visible && viewer.opened
                                 && !MotionPolicy.suspended
                        source: viewer.animateGifs ? viewer.animatedSource : ""
                        // Keeps the bridge from evicting the file mid-play.
                        AnimationFileHold {}
                        onStatusChanged: {
                            if (status === Image.Ready && viewer.baseWidth === 0)
                                viewer.fitImage(implicitWidth, implicitHeight)
                        }
                    }
                }

                WheelHandler {
                    target: null
                    // Qt's Wayland plugin can report every pointer, the mouse included,
                    // as a TouchPad; Mouse alone left the wheel dead there.
                    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                    onWheel: (event) => {
                        // A touchpad reports pixels and pans; a vertical mouse wheel zooms.
                        const touchpad = event.pixelDelta.x !== 0
                                       || event.pixelDelta.y !== 0
                        if ((event.modifiers & Qt.ControlModifier)
                                || (!touchpad && event.angleDelta.y !== 0
                                    && !(event.modifiers & Qt.ShiftModifier))) {
                            const steps = (touchpad ? event.pixelDelta.y
                                                    : event.angleDelta.y) / 120
                            // event.x/y are content coordinates here, not the viewport's.
                            viewer.gestureZoomAt(
                                flick.mapFromItem(null, point.scenePosition),
                                Math.pow(1.2, steps))
                            return
                        }
                        var dx = event.pixelDelta.x !== 0
                                 ? event.pixelDelta.x
                                 : event.angleDelta.x / 120 * 60
                        var dy = event.pixelDelta.y !== 0
                                 ? event.pixelDelta.y
                                 : event.angleDelta.y / 120 * 60
                        if ((event.modifiers & Qt.ShiftModifier)
                                && dx === 0
                                && flick.contentWidth > flick.width + 1) {
                            dx = dy
                            dy = 0
                        }
                        flick.contentX = Math.max(
                            0, Math.min(flick.contentWidth - flick.width,
                                        flick.contentX - dx))
                        flick.contentY = Math.max(
                            0, Math.min(flick.contentHeight - flick.height,
                                        flick.contentY - dy))
                    }
                }
                PinchHandler {
                    target: null
                    property real startZoom: 1.0
                    onActiveChanged: if (active) startZoom = viewer.zoom
                    onActiveScaleChanged: if (active)
                        viewer.gestureZoomAt(
                            flick.mapFromItem(null, centroid.scenePosition),
                            startZoom * activeScale / viewer.zoom)
                }
            }

            Item {
                id: viewerSpinner
                objectName: "viewerSpinner"
                anchors.centerIn: parent
                implicitWidth: 34
                implicitHeight: 34
                width: implicitWidth
                height: implicitHeight
                readonly property bool running:
                    viewer.opened && !viewer.bridgeFailed
                    && ((viewer.usesBridge && viewer.bridgeSource === ""
                         && viewer.animatedSource === ""
                         && !viewer.showingPlaceholder)
                        || staticImage.status === Image.Loading
                        || animatedImage.status === Image.Loading)
                property bool delayElapsed: false
                visible: running && delayElapsed
                function restartDelay() {
                    delayElapsed = false
                    if (running)
                        delayTimer.restart()
                    else
                        delayTimer.stop()
                }
                onRunningChanged: restartDelay()
                Timer {
                    id: delayTimer
                    interval: 400
                    onTriggered: viewerSpinner.delayElapsed = viewerSpinner.running
                }
                Connections {
                    target: viewer
                    function onCurrentIndexChanged() { viewerSpinner.restartDelay() }
                    function onClosed() { viewerSpinner.restartDelay() }
                }
                Rectangle {
                    anchors.fill: parent
                    radius: width / 2
                    color: "transparent"
                    border.width: 3
                    border.color: AppTheme.scrimSurfaceRaised
                }
                Item {
                    anchors.fill: parent
                    transformOrigin: Item.Center
                    Rectangle {
                        width: 9; height: 9; radius: 4.5
                        color: AppTheme.scrimInk
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: -3
                    }
                    RotationAnimator on rotation {
                        running: viewerSpinner.visible
                                 && !MotionPolicy.suspended
                                 && !AppTheme.reducedMotion
                        from: 0
                        to: 360
                        duration: 900
                        loops: Animation.Infinite
                    }
                }
            }
            ColumnLayout {
                objectName: "viewerErrorState"
                anchors.centerIn: parent
                visible: viewer.bridgeFailed
                         || (viewer.tooLarge && !animatedImage.visible)
                         || staticImage.status === Image.Error
                         || animatedImage.status === Image.Error
                spacing: AppTheme.spacing8
                Label {
                    objectName: "viewerErrorLabel"
                    textFormat: Text.PlainText
                    text: viewer.tooLarge && !viewer.bridgeFailed
                          ? qsTr("This image is too large to preview. Download it to view it.")
                          : qsTr("The image could not be loaded.")
                    color: AppTheme.scrimInk
                }
                AppButton {
                    visible: !viewer.tooLarge || viewer.bridgeFailed
                    Layout.alignment: Qt.AlignHCenter
                    kind: "primary"
                    text: qsTr("Retry")
                    onClicked: viewer.loadCurrent()
                }
            }

            IconButton {
                objectName: "viewerPrevButton"
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: AppTheme.spacing12
                visible: viewer.totalEntries > 1 && chrome.shown
                iconName: "chevron_left"
                iconSize: 26
                implicitWidth: 40; implicitHeight: 40
                iconColorOverride: AppTheme.scrimInk
                background: Rectangle {
                    radius: AppTheme.radiusPill
                    color: AppTheme.scrimBackdrop
                }
                Accessible.name: qsTr("Previous image")
                onClicked: viewer.step(-1)
            }
            IconButton {
                objectName: "viewerNextButton"
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.rightMargin: AppTheme.spacing12
                visible: viewer.totalEntries > 1 && chrome.shown
                iconName: "chevron_right"
                iconSize: 26
                implicitWidth: 40; implicitHeight: 40
                iconColorOverride: AppTheme.scrimInk
                background: Rectangle {
                    radius: AppTheme.radiusPill
                    color: AppTheme.scrimBackdrop
                }
                Accessible.name: qsTr("Next image")
                onClicked: viewer.step(1)
            }
        }

        RowLayout {
            id: headerRow
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: AppTheme.spacing12
            anchors.rightMargin: AppTheme.spacing12 + 36 + AppTheme.spacing8
            spacing: AppTheme.spacing8
            visible: opacity > 0
            opacity: chrome.shown ? 1.0 : 0.0
            Behavior on opacity {
                enabled: !AppTheme.reducedMotion
                NumberAnimation { duration: 180 }
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    text: viewer.current !== null ? viewer.current.filename : ""
                    color: AppTheme.scrimInk
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightStrong
                    elide: Label.ElideMiddle
                }
                Label {
                    objectName: "viewerSubtitle"
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    text: viewer.current !== null
                          && viewer.currentSender.length > 0
                          ? qsTr("%1 · %2")
                                .arg(viewer.currentSender)
                                .arg(Qt.locale(AppLocale.name).toString(viewer.current.timestamp,
                                                       "d MMM yyyy hh:mm"))
                          : viewer.current !== null
                            ? (viewer.current.linkHost || "") : ""
                    color: AppTheme.scrimInkMuted
                    font.pixelSize: AppTheme.textMeta
                    elide: Label.ElideRight
                }
            }
        }

        IconButton {
            objectName: "viewerCloseButton"
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: AppTheme.spacing12
            iconName: "close"
            iconSize: 20
            implicitWidth: 36; implicitHeight: 36
            iconColorOverride: AppTheme.scrimInk
            Accessible.name: qsTr("Close image viewer")
            onClicked: viewer.close()
        }

        ListView {
            id: thumbStrip
            objectName: "viewerThumbnailStrip"
            orientation: ListView.Horizontal
            model: viewer.entries
            spacing: 4
            clip: true
            height: 48
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: toolbar.top
            anchors.bottomMargin: AppTheme.spacing12

            readonly property int cell: 48 + spacing
            width: {
                var avail = parent.width - AppTheme.spacing16 * 2
                var fit = Math.max(1, Math.floor((avail + spacing) / cell))
                var all = viewer.entries.length * cell - spacing
                return Math.min(all, fit * cell - spacing)
            }
            snapMode: ListView.SnapToItem
            visible: opacity > 0
            opacity: (viewer.totalEntries > 1 && chrome.shown) ? 1.0 : 0.0
            Behavior on opacity {
                enabled: !AppTheme.reducedMotion
                NumberAnimation { duration: 180 }
            }
            onCurrentIndexChanged: { userScrolled = false; ensureCurrentVisible() }
            currentIndex: viewer.currentIndex
            property bool userScrolled: false
            onMovementStarted: userScrolled = true
            onWidthChanged: if (!userScrolled) ensureCurrentVisible()
            onCountChanged: if (!userScrolled) ensureCurrentVisible()
            function ensureCurrentVisible() {
                if (count > 0 && currentIndex >= 0)
                    positionViewAtIndex(currentIndex, ListView.Contain)
            }
            Connections {
                target: viewer
                function onOpened() {
                    thumbStrip.userScrolled = false
                    thumbStrip.ensureCurrentVisible()
                }
            }

            WheelHandler {
                objectName: "viewerThumbnailWheel"
                target: null
                acceptedModifiers: Qt.NoModifier
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                property real residual: 0
                property real angleResidual: 0
                onWheel: (event) => {
                    var px = event.pixelDelta.x !== 0 ? event.pixelDelta.x
                                                      : event.pixelDelta.y
                    var d = event.angleDelta.x !== 0 ? event.angleDelta.x
                                                     : event.angleDelta.y
                    var cells
                    if (px !== 0) {
                        residual += px
                        cells = Math.trunc(residual / thumbStrip.cell)
                        residual -= cells * thumbStrip.cell
                    } else {
                        angleResidual += d
                        cells = Math.trunc(angleResidual / 120)
                        angleResidual -= cells * 120
                    }
                    var maxX = thumbStrip.contentWidth - thumbStrip.width
                               + thumbStrip.originX
                    var base = Math.round((thumbStrip.contentX
                                           - thumbStrip.originX)
                                          / thumbStrip.cell) * thumbStrip.cell
                                + thumbStrip.originX
                    thumbStrip.contentX = Math.max(
                        thumbStrip.originX,
                        Math.min(maxX, base - cells * thumbStrip.cell))
                    thumbStrip.userScrolled = true
                    event.accepted = true
                }
            }

            TapHandler {
                gesturePolicy: TapHandler.WithinBounds
                onTapped: {}
            }

            delegate: Item {
                id: thumbItem
                required property int index
                required property var modelData
                width: 48
                height: 48
                readonly property bool isCurrent: index === viewer.currentIndex
                readonly property int ordinal:
                    modelData.imageIndex !== undefined ? modelData.imageIndex
                                                       : index
                readonly property int total: viewer.totalEntries

                Image {
                    id: thumbImage
                    anchors.fill: parent
                    // mediaSource() answers a miss with "" and fetches; the
                    // bytes arrive later via mediaCached. resolveTick
                    // re-evaluates the binding then (as in EmojiPicker and
                    // EmojiCompletionPopup).
                    property int resolveTick: 0
                    source: {
                        var _tick = resolveTick
                        return (modelData.mediaKey || "").length > 0
                               && app.mediaBridge.supported
                            ? app.mediaBridge.mediaSource(modelData.mediaKey,
                                                          "list_thumb")
                            : (modelData.httpUrl || "")
                    }
                    Connections {
                        target: app.mediaBridge
                        function onMediaCached(cacheKey) {
                            if ((thumbItem.modelData.mediaKey || "").length > 0
                                && cacheKey.endsWith(
                                       ":" + thumbItem.modelData.mediaKey))
                                thumbImage.resolveTick++
                        }
                    }
                    fillMode: Image.PreserveAspectCrop
                    sourceSize.width: 144
                    asynchronous: true
                    smooth: true
                    mipmap: true
                }
                Rectangle {
                    anchors.fill: parent
                    color: AppTheme.scrimBackdrop
                    opacity: thumbItem.isCurrent
                             ? 0.0 : (thumbHover.hovered ? 0.15 : 0.5)
                    Behavior on opacity {
                        enabled: !AppTheme.reducedMotion
                        NumberAnimation { duration: 120 }
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    color: "transparent"
                    border.width: thumbItem.isCurrent ? 2 : 0
                    border.color: AppTheme.scrimInk
                }
                HoverHandler {
                    id: thumbHover
                    cursorShape: Qt.PointingHandCursor
                }
                TapHandler {
                    gesturePolicy: TapHandler.WithinBounds
                    onTapped: viewer.showAt(thumbItem.index)
                }

                Accessible.role: Accessible.Button
                Accessible.name: thumbItem.isCurrent
                    ? qsTr("Image %1 of %2, shown")
                          .arg(thumbItem.ordinal + 1).arg(thumbItem.total)
                    : qsTr("Image %1 of %2")
                          .arg(thumbItem.ordinal + 1).arg(thumbItem.total)
                Accessible.onPressAction: viewer.showAt(thumbItem.index)
            }
        }

        Rectangle {
            id: toolbar
            objectName: "viewerToolbar"
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: AppTheme.spacing16
            width: toolbarRow.implicitWidth + AppTheme.spacing12 * 2
            height: 44
            radius: AppTheme.radiusPill
            color: AppTheme.scrimSurface
            border.width: 1
            border.color: AppTheme.scrimBorder
            visible: opacity > 0
            opacity: chrome.shown ? 1.0 : 0.0
            Behavior on opacity {
                enabled: !AppTheme.reducedMotion
                NumberAnimation { duration: 180 }
            }
            HoverHandler { id: toolbarHover }

            RowLayout {
                id: toolbarRow
                anchors.centerIn: parent
                spacing: 2
                IconButton {
                    objectName: "viewerZoomOutButton"
                    iconName: "zoom_out"
                    iconSize: 20
                    implicitWidth: 32; implicitHeight: 32
                    iconColorOverride: AppTheme.scrimInk
                    Accessible.name: qsTr("Zoom out")
                    ToolTip.text: qsTr("Zoom out (−)")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: viewer.zoomStep(1 / 1.2)
                }
                Label {
                    objectName: "viewerZoomLabel"
                    text: viewer.percentZoom + "%"
                    color: AppTheme.scrimInkStrong
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightStrong
                    horizontalAlignment: Text.AlignHCenter
                    Layout.minimumWidth: 44
                }
                IconButton {
                    objectName: "viewerZoomInButton"
                    iconName: "zoom_in"
                    iconSize: 20
                    implicitWidth: 32; implicitHeight: 32
                    iconColorOverride: AppTheme.scrimInk
                    Accessible.name: qsTr("Zoom in")
                    ToolTip.text: qsTr("Zoom in (+)")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: viewer.zoomStep(1.2)
                }
                Rectangle {
                    width: 1; height: 22
                    color: AppTheme.scrimBorder
                    Layout.leftMargin: 4
                    Layout.rightMargin: 4
                }
                IconButton {
                    objectName: "viewerFitButton"
                    iconName: "fit_screen"
                    iconSize: 20
                    implicitWidth: 32; implicitHeight: 32
                    iconColorOverride: AppTheme.scrimInk
                    Accessible.name: qsTr("Fit to window")
                    ToolTip.text: qsTr("Fit to window (F)")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: viewer.fitView()
                }
                AbstractButton {
                    id: actualSizeButton
                    objectName: "viewerActualSizeButton"
                    implicitWidth: 34; implicitHeight: 32
                    focusPolicy: Qt.TabFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Actual size")
                    ToolTip.text: qsTr("Actual size (0)")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: viewer.actualSize()
                    background: Rectangle {
                        radius: AppTheme.radiusSm
                        color: actualSizeButton.hovered
                               ? AppTheme.scrimSurfaceRaised : "transparent"
                        border.width: actualSizeButton.visualFocus ? 2 : 0
                        border.color: AppTheme.focusRing
                    }
                    contentItem: ControlLabel {
                        text: "1:1"
                        color: AppTheme.scrimInkStrong
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightBold
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
                Rectangle {
                    width: 1; height: 22
                    color: AppTheme.scrimBorder
                    Layout.leftMargin: 4
                    Layout.rightMargin: 4
                }
                AbstractButton {
                    id: backgroundButton
                    objectName: "viewerBackgroundButton"
                    implicitWidth: 34; implicitHeight: 32
                    focusPolicy: Qt.TabFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Toggle solid black background")
                    ToolTip.text: viewer.solidBackground
                                  ? qsTr("Use dimmed background")
                                  : qsTr("Use solid black background")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: app.settings.imageViewerBlackBackground =
                               !viewer.solidBackground
                    background: Rectangle {
                        radius: AppTheme.radiusSm
                        color: backgroundButton.hovered
                               ? AppTheme.scrimSurfaceRaised : "transparent"
                        border.width: backgroundButton.visualFocus ? 2 : 0
                        border.color: AppTheme.focusRing
                    }
                    contentItem: Item {
                        Rectangle {
                            anchors.centerIn: parent
                            width: 16; height: 16; radius: 8
                            color: viewer.solidBackground
                                   ? "#000000" : AppTheme.scrimSurface
                            border.width: 1
                            border.color: AppTheme.scrimInkMuted
                        }
                    }
                }
                Rectangle {
                    width: 1; height: 22
                    color: AppTheme.scrimBorder
                    Layout.leftMargin: 4
                    Layout.rightMargin: 4
                    visible: viewer.usesBridge
                }
                IconButton {
                    objectName: "viewerOpenInBrowserButton"
                    visible: viewer.currentLinkUrl.length > 0 && !viewer.currentLinkIsMxc
                    iconName: "link"
                    iconSize: 20
                    implicitWidth: 32; implicitHeight: 32
                    iconColorOverride: AppTheme.scrimInk
                    Accessible.name: qsTr("Open in browser")
                    ToolTip.text: qsTr("Open in browser")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: app.media.openWebUrl(viewer.currentLinkUrl)
                }
                IconButton {
                    objectName: "viewerSaveButton"
                    visible: viewer.usesBridge
                    iconName: "download"
                    iconSize: 20
                    implicitWidth: 32; implicitHeight: 32
                    iconColorOverride: AppTheme.scrimInk
                    Accessible.name: qsTr("Download image")
                    ToolTip.text: qsTr("Download")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    onClicked: viewer.saveCurrent(false)
                }
            }
        }

        RowLayout {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.margins: AppTheme.spacing8
            visible: opacity > 0
            opacity: chrome.shown || saveNotice.text.length > 0
                     || viewer.ocrNoticeText.length > 0 ? 1.0 : 0.0
            Behavior on opacity {
                enabled: !AppTheme.reducedMotion
                NumberAnimation { duration: 180 }
            }
            RowLayout {
                spacing: AppTheme.spacing8
                visible: viewer.ocrNoticeText.length > 0
                Label {
                    id: ocrNotice
                    objectName: "imageViewerOcrNotice"
                    text: viewer.ocrNoticeText
                    color: AppTheme.scrimInkMuted
                    font.pixelSize: AppTheme.textMeta
                    Timer {
                        id: ocrCopyTimer
                        interval: 4000
                        onTriggered: viewer.ocrCopyFeedback = ""
                    }
                }
                AppButton {
                    objectName: "viewerCopyText"
                    visible: viewer.currentOcrDone && viewer.ocrActionAvailable
                    text: qsTr("Copy text")
                    onClicked: viewer.copyOcrText()
                }
            }
            Label {
                id: saveNotice
                objectName: "imageViewerSaveNotice"
                property bool ok: true
                visible: text.length > 0
                color: ok ? AppTheme.scrimSuccessInk : AppTheme.scrimDangerInk
                font.pixelSize: AppTheme.textMeta
                Timer {
                    id: saveNoticeTimer
                    interval: 5000
                    onTriggered: saveNotice.text = ""
                }
            }
            Item { Layout.fillWidth: true }
            Label {
                visible: viewer.totalEntries > 1
                text: qsTr("%1 of %2").arg(viewer.currentOrdinal + 1)
                                      .arg(viewer.totalEntries)
                color: AppTheme.scrimInkMuted
                font.pixelSize: AppTheme.textMeta
            }
        }
    }
}
