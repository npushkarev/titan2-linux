// SPDX-License-Identifier: GPL-2.0-or-later
// Titan 2 Power & Hardware Control Center for Lomiri.
import QtQuick 2.12
import Lomiri.Components 1.3

MainView {
    id: root
    applicationName: "titan2-power"
    width: units.gu(46)
    height: units.gu(72)

    property string noticeText: ""
    readonly property var names: ["Экономия", "Баланс", "Максимум"]
    readonly property var hints: [
        "Ядра A78 до 1,4 ГГц. Меньше греется, дольше работает.",
        "Ядра A78 до 2,0 ГГц.",
        "Ядра A78 до 2,5 ГГц. Самый быстрый режим."
    ]
    readonly property var rearPages: ["Часы", "Питание", "Инструм.", "Тест"]
    readonly property var rearTimeouts: ["10 с", "15 с", "30 с", "60 с"]
    readonly property var sideKeyNames: ["Фонарик", "Задний экран", "Выкл"]

    Connections {
        target: power
        onNotice: {
            root.noticeText = text
            noticeTimer.restart()
        }
    }
    Timer { id: noticeTimer; interval: 5000; onTriggered: root.noticeText = "" }
    Timer { interval: 3000; running: true; repeat: true; onTriggered: power.refresh() }

    Page {
        anchors.fill: parent
        header: PageHeader { id: head; title: "Питание и железо" }

        Flickable {
            anchors { top: head.bottom; left: parent.left; right: parent.right; bottom: parent.bottom }
            contentWidth: width
            contentHeight: contentColumn.height + units.gu(6)
            clip: true

            Column {
                id: contentColumn
                anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(2) }
                spacing: units.gu(2)

                Label {
                    width: parent.width
                    visible: root.noticeText !== ""
                    wrapMode: Text.WordWrap
                    color: theme.palette.normal.activity
                    text: root.noticeText
                    font.bold: true
                }

                // Battery & USB-C card
                Rectangle {
                    visible: power.batterySummary !== "" || power.chargerSummary !== ""
                    width: parent.width
                    height: battCol.height + units.gu(2.5)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground
                    Column {
                        id: battCol
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                        spacing: units.gu(0.6)
                        Label {
                            visible: power.batterySummary !== ""
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: "Батарея: " + power.batterySummary
                            textSize: Label.Medium
                            font.bold: true
                        }
                        Label {
                            visible: power.batteryHealth !== ""
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: power.batteryHealth
                            textSize: Label.Small
                        }
                        Label {
                            visible: power.chargerSummary !== ""
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: power.chargerSummary
                            textSize: Label.Small
                        }
                        Label {
                            visible: power.temperature >= 0
                            text: "Температура датчика: " + power.temperature + " °C"
                            textSize: Label.Small
                        }
                    }
                }

                // CPU power profiles
                Label { text: "Режим мощности CPU"; textSize: Label.Large }
                Repeater {
                    model: root.names
                    Rectangle {
                        width: parent.width
                        height: units.gu(7.5)
                        radius: units.gu(1)
                        color: power.profileIndex === index ? theme.palette.normal.positive : theme.palette.normal.foreground
                        Column {
                            anchors { verticalCenter: parent.verticalCenter; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                            Label {
                                text: modelData
                                textSize: Label.Medium
                                font.bold: true
                                color: power.profileIndex === index ? theme.palette.normal.positiveText : theme.palette.normal.foregroundText
                            }
                            Label {
                                width: parent.width
                                text: root.hints[index]
                                textSize: Label.Small
                                wrapMode: Text.WordWrap
                                color: power.profileIndex === index ? theme.palette.normal.positiveText : theme.palette.normal.foregroundText
                            }
                        }
                        MouseArea { anchors.fill: parent; onClicked: power.pickProfile(index) }
                    }
                }

                // GPU idle power-off
                Row {
                    width: parent.width
                    spacing: units.gu(2)
                    Column {
                        width: parent.width - gpuSw.width - units.gu(2)
                        Label { text: "Энергосбережение GPU"; textSize: Label.Medium; font.bold: true }
                        Label { width: parent.width; wrapMode: Text.WordWrap; textSize: Label.Small; text: power.gpuSummary }
                    }
                    Switch {
                        id: gpuSw
                        anchors.verticalCenter: parent.verticalCenter
                        checked: power.gpuIdleOn
                        onClicked: power.setGpuIdle(checked)
                    }
                }

                // Rear display card
                Rectangle {
                    width: parent.width
                    height: rearCol.height + units.gu(3)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground
                    Column {
                        id: rearCol
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                        spacing: units.gu(1.2)
                        Row {
                            width: parent.width
                            spacing: units.gu(1.5)
                            Column {
                                width: parent.width - rearSw.width - units.gu(1.5)
                                Label { text: "Задний экран"; textSize: Label.Large; font.bold: true }
                                Label { width: parent.width; wrapMode: Text.WordWrap; textSize: Label.Small; text: power.rearSummary }
                            }
                            Switch {
                                id: rearSw
                                anchors.verticalCenter: parent.verticalCenter
                                checked: power.rearEnabled
                                onClicked: power.setRearEnabled(checked)
                            }
                        }
                        Row {
                            width: parent.width
                            spacing: units.gu(1)
                            Button {
                                width: (parent.width - units.gu(1)) / 2
                                text: "Разбудить"
                                color: theme.palette.normal.positive
                                onClicked: power.rearCmd("wake")
                            }
                            Button {
                                width: (parent.width - units.gu(1)) / 2
                                text: "Погасить"
                                onClicked: power.rearCmd("sleep")
                            }
                        }
                        Label { text: "Страница:"; textSize: Label.Small }
                        Row {
                            width: parent.width
                            spacing: units.gu(0.8)
                            Repeater {
                                model: root.rearPages
                                Button {
                                    width: (parent.width - units.gu(2.4)) / 4
                                    text: modelData
                                    color: power.rearPageIndex === index ? theme.palette.normal.activity : theme.palette.normal.base
                                    onClicked: power.pickRearPage(index)
                                }
                            }
                        }
                        Label { text: "Автосон:"; textSize: Label.Small }
                        Row {
                            width: parent.width
                            spacing: units.gu(0.8)
                            Repeater {
                                model: root.rearTimeouts
                                Button {
                                    width: (parent.width - units.gu(2.4)) / 4
                                    text: modelData
                                    color: power.rearTimeoutIndex === index ? theme.palette.normal.activity : theme.palette.normal.base
                                    onClicked: power.pickRearTimeout(index)
                                }
                            }
                        }
                        Label { text: "Яркость заднего OLED: " + power.rearBrightness; textSize: Label.Small }
                        Slider {
                            width: parent.width
                            minimumValue: 20
                            maximumValue: 255
                            stepSize: 5
                            value: power.rearBrightness
                            onPressedChanged: if (!pressed) power.setRearBrightness(Math.round(value))
                        }
                        Row {
                            width: parent.width
                            spacing: units.gu(1.5)
                            Column {
                                width: parent.width - rearQuietSw.width - units.gu(1.5)
                                Label { text: "Ночной режим (23:00–07:00)"; textSize: Label.Small; font.bold: true }
                                Label { width: parent.width; wrapMode: Text.WordWrap; textSize: Label.XSmall; text: "Не будить по SMS ночью (звонки и касание работают)" }
                            }
                            Switch {
                                id: rearQuietSw
                                anchors.verticalCenter: parent.verticalCenter
                                checked: power.rearQuiet
                                onClicked: power.setRearQuiet(checked)
                            }
                        }
                    }
                }

                // Screen, autobrightness, torch, keyboard backlight, vibrator
                Row {
                    visible: power.alsAvailable
                    width: parent.width
                    spacing: units.gu(2)
                    Column {
                        width: parent.width - autoBrightSw.width - units.gu(2)
                        Label { text: "Автояркость переднего экрана"; textSize: Label.Medium; font.bold: true }
                        Label { width: parent.width; wrapMode: Text.WordWrap; textSize: Label.Small; text: "По датчику освещённости (SCP ALS)" }
                    }
                    Switch {
                        id: autoBrightSw
                        anchors.verticalCenter: parent.verticalCenter
                        checked: power.autoBrightness
                        onClicked: power.setAutoBrightness(checked)
                    }
                }

                Row {
                    width: parent.width
                    spacing: units.gu(2)
                    Label {
                        width: parent.width - keep.width - units.gu(2)
                        anchors.verticalCenter: parent.verticalCenter
                        text: "Не гасить передний экран"
                        textSize: Label.Medium
                    }
                    Switch {
                        id: keep
                        anchors.verticalCenter: parent.verticalCenter
                        checked: power.screenStaysOn
                        onClicked: power.keepScreenOn(checked)
                    }
                }

                Row {
                    width: parent.width
                    spacing: units.gu(2)
                    Label {
                        width: parent.width - torch.width - units.gu(2)
                        anchors.verticalCenter: parent.verticalCenter
                        text: "Фонарик"
                        textSize: Label.Medium
                    }
                    Switch {
                        id: torch
                        anchors.verticalCenter: parent.verticalCenter
                        checked: power.torchOn
                        onClicked: power.setTorch(checked)
                    }
                }

                Column {
                    width: parent.width
                    spacing: units.gu(0.5)
                    Label { text: "Подсветка клавиатуры: " + power.kbdBrightness; textSize: Label.Medium }
                    Slider {
                        width: parent.width
                        minimumValue: 0
                        maximumValue: 255
                        stepSize: 15
                        value: power.kbdBrightness
                        onPressedChanged: if (!pressed) power.setKbdBrightness(Math.round(value))
                    }
                }

                Column {
                    width: parent.width
                    spacing: units.gu(0.5)
                    Label { text: "Громкость динамика: " + power.volumePct + "%"; textSize: Label.Medium }
                    Slider {
                        width: parent.width
                        minimumValue: 0
                        maximumValue: 100
                        stepSize: 5
                        value: power.volumePct
                        onPressedChanged: if (!pressed) power.setVolume(Math.round(value))
                    }
                }

                Row {
                    width: parent.width
                    spacing: units.gu(1)
                    Button {
                        width: (parent.width - units.gu(2)) / 3
                        text: "Вибро тест"
                        onClicked: power.testVibrate()
                    }
                    Button {
                        width: (parent.width - units.gu(2)) / 3
                        text: "USB-C: USB"
                        onClicked: power.setHeadsetMode("usb")
                    }
                    Button {
                        width: (parent.width - units.gu(2)) / 3
                        text: "USB-C: Аудио"
                        onClicked: power.setHeadsetMode("audio")
                    }
                }

                // Programmable side key (gpio_key-func, EV_KEY 250)
                Column {
                    width: parent.width
                    spacing: units.gu(0.6)
                    Label { text: "Боковая кнопка"; textSize: Label.Medium; font.bold: true }
                    Label {
                        width: parent.width
                        wrapMode: Text.WordWrap
                        textSize: Label.Small
                        text: "Короткое нажатие (при вкл. экране) или удержание 0,6 с (в том числе при выкл. экране)"
                    }
                    Row {
                        width: parent.width
                        spacing: units.gu(0.8)
                        Repeater {
                            model: root.sideKeyNames
                            Button {
                                width: (parent.width - units.gu(1.6)) / 3
                                text: modelData
                                color: power.sideKeyIndex === index ? theme.palette.normal.activity : theme.palette.normal.base
                                onClicked: power.pickSideKey(index)
                            }
                        }
                    }
                }

                // SCP SensorHub hardware sensors card
                Rectangle {
                    width: parent.width
                    height: sensCol.height + units.gu(2.5)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground
                    Column {
                        id: sensCol
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                        spacing: units.gu(1)
                        Label { text: "Аппаратные датчики (SCP)"; textSize: Label.Medium; font.bold: true }
                        Label { width: parent.width; wrapMode: Text.WordWrap; textSize: Label.Small; text: power.sensorsSummary }
                        Button {
                            width: parent.width
                            text: "Считать датчики сейчас"
                            onClicked: power.sampleSensors()
                        }
                    }
                }

                // Hardware RTC card
                Rectangle {
                    width: parent.width
                    height: rtcCol.height + units.gu(2.5)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground
                    Column {
                        id: rtcCol
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                        spacing: units.gu(1)
                        Label { text: "Аппаратные часы (RTC)"; textSize: Label.Medium; font.bold: true }
                        Label { width: parent.width; wrapMode: Text.WordWrap; textSize: Label.Small; text: power.rtcSummary }
                        Button {
                            width: parent.width
                            text: "Синхронизировать RTC с системой"
                            onClicked: power.syncRtcNow()
                        }
                    }
                }
            }
        }
    }
}
