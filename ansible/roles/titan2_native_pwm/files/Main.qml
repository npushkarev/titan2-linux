// SPDX-License-Identifier: GPL-2.0-or-later
// Titan 2 Universal IR Remote app for Lomiri (TV, AC, Custom codes, QWERTY shortcuts).
import QtQuick 2.12
import Lomiri.Components 1.3

MainView {
    id: root
    applicationName: "titan2-ir"
    width: units.gu(46)
    height: units.gu(46)

    property string statusText: irctl.deviceReady
        ? "Направьте верхний торец телефона на устройство"
        : "ИК-передатчик /dev/lirc0 не найден"
    property bool statusError: !irctl.deviceReady
    property bool showNumpad: false
    property bool txLit: false

    // Press-and-hold auto-repeat state for TV vol/ch/D-pad buttons
    property string holdCmd: ""
    property bool holdDidFire: false

    // Press-and-hold auto-repeat state for AC temperature
    property int holdTempDelta: 0
    property bool holdTempDidFire: false

    // Custom tab form state
    property int customProtoIndex: 0
    readonly property var tabLabels: ["ТВ", "Кондиц.", "Свой"]
    readonly property var acModeLabels: ["Охл", "Тепло", "Сушка", "Вент", "Авто"]
    readonly property var acModeNames: ["Охлаждение", "Обогрев", "Осушение", "Вентиляция", "Авто"]
    readonly property var acFanLabels: ["Авто", "Мин", "Сред", "Макс"]
    readonly property var customProtos: ["nec", "necext", "samsung", "sony", "rc5", "panasonic", "raw"]
    readonly property var customProtoLabels: ["NEC", "NECext", "Samsung", "Sony", "RC5", "Pana", "Raw"]
    readonly property var customProtoHints: [
        "NEC: адрес команда (напр. 0x04 0x08)",
        "NECext: байт1 байт2 команда (напр. 0x00 0xBF 0x0D)",
        "Samsung: адрес команда (напр. 0x07 0x02)",
        "Sony SIRC-12: адрес 0..31, команда 0..127 (напр. 0x01 0x15)",
        "RC5/RC5X: адрес 0..31, команда 0..127 (напр. 0x00 0x0C)",
        "Panasonic: устр подустр команда (напр. 128 0 61)",
        "Raw: нечётное число мкс (напр. 9000 4500 560)"
    ]
    readonly property var customProtoPlaceholders: [
        "0x04 0x08",
        "0x00 0xBF 0x0D",
        "0x07 0x02",
        "0x01 0x15",
        "0x00 0x0C",
        "128 0 61",
        "9000 4500 560"
    ]

    function beginHold(cmd) {
        holdCmd = cmd
        holdDidFire = false
        holdTimer.interval = 420
        holdTimer.restart()
    }
    function endHold() {
        holdTimer.stop()
        holdCmd = ""
    }
    function clickHoldButton(cmd) {
        var repeated = holdDidFire
        endHold()
        if (!repeated)
            irctl.sendButton(cmd)
    }

    function beginTempHold(delta) {
        holdTempDelta = delta
        holdTempDidFire = false
        tempHoldTimer.interval = 380
        tempHoldTimer.restart()
    }
    function endTempHold() {
        tempHoldTimer.stop()
        holdTempDelta = 0
    }
    function clickTempHold(delta) {
        var repeated = holdTempDidFire
        endTempHold()
        if (!repeated)
            irctl.stepAcTemp(delta)
    }

    Timer {
        id: holdTimer
        interval: 420
        repeat: true
        onTriggered: {
            if (root.holdCmd !== "") {
                root.holdDidFire = true
                interval = 260
                irctl.sendButton(root.holdCmd)
            }
        }
    }

    Timer {
        id: tempHoldTimer
        interval: 380
        repeat: true
        onTriggered: {
            if (root.holdTempDelta !== 0) {
                root.holdTempDidFire = true
                interval = 180
                irctl.stepAcTemp(root.holdTempDelta)
            }
        }
    }

    Timer {
        id: flashTimer
        interval: 180
        onTriggered: root.txLit = false
    }

    Connections {
        target: irctl
        function onStatusChanged(text, isError) {
            root.statusText = text
            root.statusError = isError
        }
        function onTxFlash() {
            root.txLit = true
            flashTimer.restart()
        }
    }

    Page {
        id: page
        anchors.fill: parent
        header: PageHeader {
            id: head
            title: "ИК-пульт"
        }

        // Physical QWERTY shortcuts on the TV tab (never intercepts Tab/Esc or TextFields).
        Item {
            id: keyTrap
            anchors.fill: parent
            focus: true
            Keys.onPressed: {
                if (irctl.tabIndex !== 0 || nameInput.activeFocus || codeInput.activeFocus)
                    return
                if (event.key === Qt.Key_Up || event.key === Qt.Key_W) {
                    irctl.sendButton("up"); event.accepted = true
                } else if (event.key === Qt.Key_Down || event.key === Qt.Key_S) {
                    irctl.sendButton("down"); event.accepted = true
                } else if (event.key === Qt.Key_Left || event.key === Qt.Key_A) {
                    irctl.sendButton("left"); event.accepted = true
                } else if (event.key === Qt.Key_Right || event.key === Qt.Key_D) {
                    irctl.sendButton("right"); event.accepted = true
                } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                    irctl.sendButton("ok"); event.accepted = true
                } else if (event.key === Qt.Key_Backspace) {
                    irctl.sendButton("back"); event.accepted = true
                } else if (event.key === Qt.Key_Plus || event.key === Qt.Key_Equal) {
                    irctl.sendButton("vol+"); event.accepted = true
                } else if (event.key === Qt.Key_Minus) {
                    irctl.sendButton("vol-"); event.accepted = true
                } else if (event.key === Qt.Key_M) {
                    irctl.sendButton("mute"); event.accepted = true
                } else if (event.key === Qt.Key_P) {
                    irctl.sendButton("power"); event.accepted = true
                } else if (event.key >= Qt.Key_0 && event.key <= Qt.Key_9) {
                    irctl.sendButton(String(event.key - Qt.Key_0)); event.accepted = true
                }
            }
        }

        // Top control bar: 3 tabs + live IR LED indicator & status
        Column {
            id: topBar
            anchors { top: head.bottom; left: parent.left; right: parent.right; margins: units.gu(1.5) }
            spacing: units.gu(1)

            Row {
                width: parent.width
                spacing: units.gu(0.8)
                Repeater {
                    model: root.tabLabels
                    Button {
                        width: (parent.width - units.gu(1.6)) / 3
                        height: units.gu(4.6)
                        text: modelData
                        color: irctl.tabIndex === index
                            ? theme.palette.normal.activity
                            : theme.palette.normal.base
                        onClicked: {
                            irctl.setTab(index)
                            scroll.contentY = 0
                            if (index === 0)
                                keyTrap.forceActiveFocus()
                        }
                    }
                }
            }

            Rectangle {
                width: parent.width
                height: units.gu(4.2)
                radius: units.gu(0.8)
                color: theme.palette.normal.foreground

                Row {
                    anchors {
                        verticalCenter: parent.verticalCenter
                        left: parent.left
                        right: parent.right
                        leftMargin: units.gu(1.2)
                        rightMargin: units.gu(1)
                    }
                    spacing: units.gu(1)

                    Rectangle {
                        id: irLed
                        anchors.verticalCenter: parent.verticalCenter
                        width: units.gu(1.4)
                        height: units.gu(1.4)
                        radius: width / 2
                        color: root.txLit
                            ? theme.palette.normal.negative
                            : (irctl.deviceReady ? theme.palette.normal.positive : theme.palette.normal.base)
                    }

                    Label {
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - irLed.width - vibBtn.width - units.gu(2)
                        elide: Text.ElideRight
                        textSize: Label.Small
                        color: root.statusError
                            ? theme.palette.normal.negative
                            : theme.palette.normal.foregroundText
                        text: root.statusText
                    }

                    Button {
                        id: vibBtn
                        anchors.verticalCenter: parent.verticalCenter
                        width: units.gu(8.5)
                        height: units.gu(3.2)
                        text: irctl.hapticEnabled ? "Вибро ●" : "Вибро ○"
                        color: irctl.hapticEnabled
                            ? theme.palette.normal.positive
                            : theme.palette.normal.base
                        onClicked: irctl.setHaptic(!irctl.hapticEnabled)
                    }
                }
            }
        }

        Flickable {
            id: scroll
            anchors {
                top: topBar.bottom
                topMargin: units.gu(1)
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
            contentWidth: width
            contentHeight: (irctl.tabIndex === 0 ? tvCol.height
                : (irctl.tabIndex === 1 ? acCol.height : customCol.height)) + units.gu(4)
            clip: true

            // ================= TAB 0: TV REMOTE =================
            Column {
                id: tvCol
                visible: irctl.tabIndex === 0
                anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                spacing: units.gu(1.4)

                // Horizontally scrollable brand chips (all 8 brands fit cleanly)
                Row {
                    width: parent.width
                    spacing: units.gu(0.8)

                    Flickable {
                        width: parent.width - scanToggle.width - units.gu(0.8)
                        height: units.gu(4.6)
                        contentWidth: brandRow.width
                        contentHeight: height
                        clip: true
                        flickableDirection: Flickable.HorizontalFlick

                        Row {
                            id: brandRow
                            spacing: units.gu(0.7)
                            Repeater {
                                model: irctl.brandLabels
                                Button {
                                    height: units.gu(4.6)
                                    width: Math.max(units.gu(8.5), brandMetrics.width + units.gu(2.6))
                                    text: modelData
                                    color: irctl.brandIndex === index
                                        ? theme.palette.normal.activity
                                        : theme.palette.normal.base
                                    onClicked: irctl.pickBrand(index)
                                    TextMetrics {
                                        id: brandMetrics
                                        text: modelData
                                        font.pixelSize: units.gu(1.9)
                                    }
                                }
                            }
                        }
                    }

                    Button {
                        id: scanToggle
                        width: units.gu(10.5)
                        height: units.gu(4.6)
                        text: irctl.scanActive ? "Закрыть" : "Подбор"
                        color: irctl.scanActive
                            ? theme.palette.normal.negative
                            : theme.palette.normal.base
                        onClicked: irctl.scanActive ? irctl.stopScan() : irctl.startScan()
                    }
                }

                // Universal TV power scanner panel
                Rectangle {
                    visible: irctl.scanActive
                    width: parent.width
                    height: scanInner.height + units.gu(2.4)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground

                    Column {
                        id: scanInner
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.2) }
                        spacing: units.gu(1)

                        Label {
                            width: parent.width
                            wrapMode: Text.WordWrap
                            font.bold: true
                            text: "Подбор ТВ (" + (irctl.scanIndex + 1) + "/" + irctl.brandLabels.length + "): " + irctl.scanBrandLabel
                        }
                        Label {
                            width: parent.width
                            wrapMode: Text.WordWrap
                            textSize: Label.Small
                            text: "Направьте телефон на телевизор и листайте марки, пока ТВ не среагирует на питание."
                        }
                        Row {
                            width: parent.width
                            spacing: units.gu(0.8)
                            Button {
                                width: (parent.width - units.gu(1.6)) / 3
                                height: units.gu(5)
                                text: "◀ Пред."
                                onClicked: irctl.scanPrev()
                            }
                            Button {
                                width: (parent.width - units.gu(1.6)) / 3
                                height: units.gu(5)
                                text: "Тест ⏻"
                                color: theme.palette.normal.negative
                                onClicked: irctl.scanTestCurrent()
                            }
                            Button {
                                width: (parent.width - units.gu(1.6)) / 3
                                height: units.gu(5)
                                text: "След. ▶"
                                onClicked: irctl.scanNext()
                            }
                        }
                        Button {
                            width: parent.width
                            height: units.gu(5.2)
                            color: theme.palette.normal.positive
                            text: "Сработало! Выбрать " + irctl.scanBrandLabel
                            onClicked: irctl.scanApply()
                        }
                    }
                }

                // Power / Mute / Input / Menu row
                Row {
                    width: parent.width
                    spacing: units.gu(0.9)
                    Button {
                        width: (parent.width - units.gu(2.7)) / 4
                        height: units.gu(5.8)
                        text: "Питание"
                        color: theme.palette.normal.negative
                        onClicked: irctl.sendButton("power")
                    }
                    Button {
                        width: (parent.width - units.gu(2.7)) / 4
                        height: units.gu(5.8)
                        text: "Звук ×"
                        onClicked: irctl.sendButton("mute")
                    }
                    Button {
                        width: (parent.width - units.gu(2.7)) / 4
                        height: units.gu(5.8)
                        text: "Вход"
                        onClicked: irctl.sendButton("input")
                    }
                    Button {
                        width: (parent.width - units.gu(2.7)) / 4
                        height: units.gu(5.8)
                        text: "Меню"
                        onClicked: irctl.sendButton("menu")
                    }
                }

                // Volume & Channel rockers with press-and-hold auto-repeat
                Row {
                    width: parent.width
                    spacing: units.gu(1.2)
                    Column {
                        width: (parent.width - units.gu(1.2)) / 2
                        spacing: units.gu(0.9)
                        Button {
                            width: parent.width; height: units.gu(5.8); text: "Громк. +"
                            onPressedChanged: pressed ? root.beginHold("vol+") : root.endHold()
                            onClicked: root.clickHoldButton("vol+")
                        }
                        Button {
                            width: parent.width; height: units.gu(5.8); text: "Громк. −"
                            onPressedChanged: pressed ? root.beginHold("vol-") : root.endHold()
                            onClicked: root.clickHoldButton("vol-")
                        }
                    }
                    Column {
                        width: (parent.width - units.gu(1.2)) / 2
                        spacing: units.gu(0.9)
                        Button {
                            width: parent.width; height: units.gu(5.8); text: "Канал +"
                            onPressedChanged: pressed ? root.beginHold("ch+") : root.endHold()
                            onClicked: root.clickHoldButton("ch+")
                        }
                        Button {
                            width: parent.width; height: units.gu(5.8); text: "Канал −"
                            onPressedChanged: pressed ? root.beginHold("ch-") : root.endHold()
                            onClicked: root.clickHoldButton("ch-")
                        }
                    }
                }

                // Ergonomic D-pad with hold-repeat on arrows
                Item {
                    width: parent.width
                    height: units.gu(18.2)
                    property real cellW: Math.min(units.gu(12.5), (width - units.gu(2)) / 3)
                    property real cellH: units.gu(5.5)

                    Button {
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: 0
                        width: parent.cellW; height: parent.cellH
                        text: "▲"
                        onPressedChanged: pressed ? root.beginHold("up") : root.endHold()
                        onClicked: root.clickHoldButton("up")
                    }
                    Button {
                        x: (parent.width - parent.cellW * 3 - units.gu(1.6)) / 2
                        y: parent.cellH + units.gu(0.8)
                        width: parent.cellW; height: parent.cellH
                        text: "◄"
                        onPressedChanged: pressed ? root.beginHold("left") : root.endHold()
                        onClicked: root.clickHoldButton("left")
                    }
                    Button {
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: parent.cellH + units.gu(0.8)
                        width: parent.cellW; height: parent.cellH
                        text: "OK"
                        color: theme.palette.normal.positive
                        onClicked: irctl.sendButton("ok")
                    }
                    Button {
                        x: (parent.width + parent.cellW + units.gu(1.6)) / 2
                        y: parent.cellH + units.gu(0.8)
                        width: parent.cellW; height: parent.cellH
                        text: "►"
                        onPressedChanged: pressed ? root.beginHold("right") : root.endHold()
                        onClicked: root.clickHoldButton("right")
                    }
                    Button {
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: (parent.cellH + units.gu(0.8)) * 2
                        width: parent.cellW; height: parent.cellH
                        text: "▼"
                        onPressedChanged: pressed ? root.beginHold("down") : root.endHold()
                        onClicked: root.clickHoldButton("down")
                    }
                }

                // Back / Home / Exit row
                Row {
                    width: parent.width
                    spacing: units.gu(0.9)
                    Button {
                        width: (parent.width - units.gu(1.8)) / 3
                        height: units.gu(5.4)
                        text: "Назад"
                        onClicked: irctl.sendButton("back")
                    }
                    Button {
                        width: (parent.width - units.gu(1.8)) / 3
                        height: units.gu(5.4)
                        text: "Домой"
                        onClicked: irctl.sendButton("home")
                    }
                    Button {
                        width: (parent.width - units.gu(1.8)) / 3
                        height: units.gu(5.4)
                        text: "Выход"
                        onClicked: irctl.sendButton("exit")
                    }
                }

                // Collapsible 0-9 numpad & media controls
                Button {
                    width: parent.width
                    height: units.gu(4.6)
                    text: root.showNumpad ? "Скрыть цифры 0–9 ▴" : "Цифры 0–9 и медиа ▾"
                    color: theme.palette.normal.base
                    onClicked: root.showNumpad = !root.showNumpad
                }

                Column {
                    visible: root.showNumpad
                    width: parent.width
                    spacing: units.gu(0.9)

                    Grid {
                        width: parent.width
                        columns: 3
                        spacing: units.gu(0.9)
                        Repeater {
                            model: ["1", "2", "3", "4", "5", "6", "7", "8", "9"]
                            Button {
                                width: (tvCol.width - units.gu(1.8)) / 3
                                height: units.gu(5.2)
                                text: modelData
                                onClicked: irctl.sendButton(modelData)
                            }
                        }
                    }

                    Button {
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: (parent.width - units.gu(1.8)) / 3
                        height: units.gu(5.2)
                        text: "0"
                        onClicked: irctl.sendButton("0")
                    }

                    Row {
                        visible: irctl.brandHasMedia
                        width: parent.width
                        spacing: units.gu(0.9)
                        Button {
                            width: (parent.width - units.gu(1.8)) / 3
                            height: units.gu(5.2)
                            text: "▶ Плей"
                            onClicked: irctl.sendButton("play")
                        }
                        Button {
                            width: (parent.width - units.gu(1.8)) / 3
                            height: units.gu(5.2)
                            text: "‖ Пауза"
                            onClicked: irctl.sendButton("pause")
                        }
                        Button {
                            width: (parent.width - units.gu(1.8)) / 3
                            height: units.gu(5.2)
                            text: "■ Стоп"
                            onClicked: irctl.sendButton("stop")
                        }
                    }
                }

                Label {
                    width: parent.width
                    wrapMode: Text.WordWrap
                    textSize: Label.XSmall
                    text: "Клавиатура Titan 2: WASD / стрелки, Enter = OK, Backspace = Назад, +/− = Громкость, M = Без звука, P = Питание, 0–9."
                }
            }

            // ================= TAB 1: AIR CONDITIONER =================
            Column {
                id: acCol
                visible: irctl.tabIndex === 1
                anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                spacing: units.gu(1.5)

                // AC brand selector
                Row {
                    width: parent.width
                    spacing: units.gu(1)
                    Repeater {
                        model: irctl.acBrandLabels
                        Button {
                            width: (parent.width - units.gu(1)) / 2
                            height: units.gu(5)
                            text: modelData
                            color: irctl.acBrandIndex === index
                                ? theme.palette.normal.activity
                                : theme.palette.normal.base
                            onClicked: irctl.pickAcBrand(index)
                        }
                    }
                }

                // Big temperature display card
                Rectangle {
                    width: parent.width
                    height: units.gu(13.5)
                    radius: units.gu(1.2)
                    color: theme.palette.normal.foreground

                    Row {
                        anchors {
                            verticalCenter: parent.verticalCenter
                            left: parent.left
                            right: parent.right
                            margins: units.gu(1.5)
                        }
                        spacing: units.gu(1.5)

                        Button {
                            anchors.verticalCenter: parent.verticalCenter
                            width: units.gu(9)
                            height: units.gu(8)
                            text: "−"
                            enabled: irctl.acTemp > irctl.acMinTemp
                            onPressedChanged: pressed ? root.beginTempHold(-1) : root.endTempHold()
                            onClicked: root.clickTempHold(-1)
                        }

                        Column {
                            anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - units.gu(21)
                            spacing: units.gu(0.4)

                            Label {
                                anchors.horizontalCenter: parent.horizontalCenter
                                text: irctl.acTemp + " °C"
                                font.pixelSize: units.gu(4.6)
                                font.bold: true
                            }
                            Label {
                                anchors.horizontalCenter: parent.horizontalCenter
                                textSize: Label.Small
                                text: root.acModeNames[irctl.acModeIndex] + " · Вент: " + root.acFanLabels[irctl.acFanIndex]
                            }
                        }

                        Button {
                            anchors.verticalCenter: parent.verticalCenter
                            width: units.gu(9)
                            height: units.gu(8)
                            text: "+"
                            enabled: irctl.acTemp < 30
                            onPressedChanged: pressed ? root.beginTempHold(1) : root.endTempHold()
                            onClicked: root.clickTempHold(1)
                        }
                    }
                }

                // Mode selector
                Label { text: "Режим работы:"; textSize: Label.Small; font.bold: true }
                Row {
                    width: parent.width
                    spacing: units.gu(0.6)
                    Repeater {
                        model: root.acModeLabels
                        Button {
                            width: (parent.width - units.gu(2.4)) / 5
                            height: units.gu(5)
                            text: modelData
                            color: irctl.acModeIndex === index
                                ? theme.palette.normal.activity
                                : theme.palette.normal.base
                            onClicked: irctl.pickAcMode(index)
                        }
                    }
                }

                // Fan speed selector
                Label { text: "Скорость вентилятора:"; textSize: Label.Small; font.bold: true }
                Row {
                    width: parent.width
                    spacing: units.gu(0.8)
                    Repeater {
                        model: root.acFanLabels
                        Button {
                            width: (parent.width - units.gu(2.4)) / 4
                            height: units.gu(5)
                            text: modelData
                            color: irctl.acFanIndex === index
                                ? theme.palette.normal.activity
                                : theme.palette.normal.base
                            onClicked: irctl.pickAcFan(index)
                        }
                    }
                }

                // Apply / Power Off buttons
                Row {
                    width: parent.width
                    spacing: units.gu(1.2)
                    Button {
                        width: (parent.width - units.gu(1.2)) * 0.62
                        height: units.gu(6.5)
                        color: theme.palette.normal.positive
                        text: "Включить / Применить"
                        onClicked: irctl.sendAc("on")
                    }
                    Button {
                        width: (parent.width - units.gu(1.2)) * 0.38
                        height: units.gu(6.5)
                        color: theme.palette.normal.negative
                        text: "Выключить"
                        onClicked: irctl.sendAc("off")
                    }
                }

                // Extra AC buttons (Coolix discrete commands vs Gree state toggles)
                Row {
                    visible: irctl.acBrandIndex === 0
                    width: parent.width
                    spacing: units.gu(0.8)
                    Button {
                        width: (parent.width - units.gu(2.4)) / 4
                        height: units.gu(5)
                        text: "Шторка"
                        onClicked: irctl.sendAc("swing")
                    }
                    Button {
                        width: (parent.width - units.gu(2.4)) / 4
                        height: units.gu(5)
                        text: "Турбо"
                        onClicked: irctl.sendAc("turbo")
                    }
                    Button {
                        width: (parent.width - units.gu(2.4)) / 4
                        height: units.gu(5)
                        text: "Сон"
                        onClicked: irctl.sendAc("sleep")
                    }
                    Button {
                        width: (parent.width - units.gu(2.4)) / 4
                        height: units.gu(5)
                        text: "Дисплей"
                        onClicked: irctl.sendAc("led")
                    }
                }

                Row {
                    visible: irctl.acBrandIndex === 1
                    width: parent.width
                    spacing: units.gu(1.2)
                    Button {
                        width: (parent.width - units.gu(1.2)) / 2
                        height: units.gu(5.2)
                        text: irctl.acSwing ? "Шторка: ВКЛ" : "Шторка: ВЫКЛ"
                        color: irctl.acSwing ? theme.palette.normal.activity : theme.palette.normal.base
                        onClicked: irctl.toggleAcSwing()
                    }
                    Button {
                        width: (parent.width - units.gu(1.2)) / 2
                        height: units.gu(5.2)
                        text: irctl.acTurbo ? "Турбо: ВКЛ" : "Турбо: ВЫКЛ"
                        color: irctl.acTurbo ? theme.palette.normal.activity : theme.palette.normal.base
                        onClicked: irctl.toggleAcTurbo()
                    }
                }

                Label {
                    width: parent.width
                    wrapMode: Text.WordWrap
                    textSize: Label.XSmall
                    text: irctl.acBrandIndex === 0
                        ? "Протокол Coolix (38 кГц): подходит для Midea, Ballu, Electrolux, Carrier, Comfee, Kentatsu, Toshiba (сплит)."
                        : "Протокол Gree (38 кГц): подходит для Gree, Cooper&Hunter, Tosot и совместимых сплит-систем."
                }
            }

            // ================= TAB 2: CUSTOM REMOTES =================
            Column {
                id: customCol
                visible: irctl.tabIndex === 2
                anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                spacing: units.gu(1.5)

                Label {
                    text: "Сохранённые кнопки (" + irctl.customButtons.length + ")"
                    textSize: Label.Medium
                    font.bold: true
                }

                Label {
                    visible: irctl.customButtons.length === 0
                    width: parent.width
                    wrapMode: Text.WordWrap
                    textSize: Label.Small
                    text: "Пока пусто. Добавьте свой ИК-код ниже (например, для проектора, ресивера, LED-ленты или вентилятора)."
                }

                Column {
                    width: parent.width
                    spacing: units.gu(0.9)
                    Repeater {
                        model: irctl.customButtons
                        Row {
                            width: parent.width
                            spacing: units.gu(0.8)

                            Rectangle {
                                width: parent.width - delBtn.width - units.gu(0.8)
                                height: units.gu(6.2)
                                radius: units.gu(0.9)
                                color: customArea.pressed
                                    ? theme.palette.normal.activity
                                    : theme.palette.normal.foreground

                                Column {
                                    anchors {
                                        verticalCenter: parent.verticalCenter
                                        left: parent.left
                                        right: parent.right
                                        margins: units.gu(1.2)
                                    }
                                    Label {
                                        width: parent.width
                                        elide: Text.ElideRight
                                        font.bold: true
                                        text: modelData.name
                                    }
                                    Label {
                                        width: parent.width
                                        elide: Text.ElideRight
                                        textSize: Label.XSmall
                                        font.family: "monospace"
                                        text: modelData.protocol.toUpperCase() + " · " + modelData.code
                                    }
                                }

                                MouseArea {
                                    id: customArea
                                    anchors.fill: parent
                                    onClicked: irctl.sendCustom(index)
                                }
                            }

                            Button {
                                id: delBtn
                                width: units.gu(5.5)
                                height: units.gu(6.2)
                                text: "×"
                                color: theme.palette.normal.negative
                                onClicked: irctl.deleteCustom(index)
                            }
                        }
                    }
                }

                // Add custom IR button card
                Rectangle {
                    width: parent.width
                    height: addForm.height + units.gu(2.4)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground

                    Column {
                        id: addForm
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.2) }
                        spacing: units.gu(1.1)

                        Label { text: "Новая кнопка"; textSize: Label.Medium; font.bold: true }

                        TextField {
                            id: nameInput
                            width: parent.width
                            placeholderText: "Название (напр. Свет / Проектор)"
                            maximumLength: 28
                        }

                        Label { text: "Протокол:"; textSize: Label.Small }

                        Flickable {
                            width: parent.width
                            height: units.gu(4.2)
                            contentWidth: protoRow.width
                            contentHeight: height
                            clip: true
                            flickableDirection: Flickable.HorizontalFlick

                            Row {
                                id: protoRow
                                spacing: units.gu(0.6)
                                Repeater {
                                    model: root.customProtoLabels
                                    Button {
                                        height: units.gu(4.2)
                                        width: units.gu(8.4)
                                        text: modelData
                                        color: root.customProtoIndex === index
                                            ? theme.palette.normal.activity
                                            : theme.palette.normal.base
                                        onClicked: root.customProtoIndex = index
                                    }
                                }
                            }
                        }

                        Label {
                            width: parent.width
                            wrapMode: Text.WordWrap
                            textSize: Label.XSmall
                            text: root.customProtoHints[root.customProtoIndex]
                        }

                        TextField {
                            id: codeInput
                            width: parent.width
                            placeholderText: root.customProtoPlaceholders[root.customProtoIndex]
                        }

                        Row {
                            width: parent.width
                            spacing: units.gu(1)
                            Button {
                                width: (parent.width - units.gu(1)) / 2
                                height: units.gu(5.2)
                                text: "Тест"
                                onClicked: irctl.testCustom(root.customProtos[root.customProtoIndex], codeInput.text)
                            }
                            Button {
                                width: (parent.width - units.gu(1)) / 2
                                height: units.gu(5.2)
                                color: theme.palette.normal.positive
                                text: "Сохранить"
                                onClicked: {
                                    if (irctl.addCustom(nameInput.text, root.customProtos[root.customProtoIndex], codeInput.text)) {
                                        nameInput.text = ""
                                        codeInput.text = ""
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
