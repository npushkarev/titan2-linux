// SPDX-License-Identifier: GPL-2.0-or-later
// The Phone app: dial pad, current call, call list, USSD answers and SMS threads. "phone" comes from titan2-phone.
import QtQuick 2.12
import Lomiri.Components 1.3

MainView {
    id: root
    applicationName: "titan2-phone"
    anchorToKeyboard: true
    width: units.gu(46)
    height: units.gu(72)

    property string dialNumber: ""
    property string ussdText: ""
    property string noticeText: ""
    readonly property color accent: theme.palette.normal.positive
    readonly property color alarm: theme.palette.normal.negative

    Connections {
        target: phone
        onNotice: {
            root.noticeText = text
            noticeTimer.restart()
        }
        onUssdAnswer: root.ussdText = text
    }

    Timer {
        id: noticeTimer
        interval: 6000
        onTriggered: root.noticeText = ""
    }

    PageStack {
        id: stack
        Component.onCompleted: push(home)
    }

    Page {
        id: home
        header: PageHeader {
            id: homeHeader
            title: sections.selectedIndex === 0 ? "Телефон" : "Сообщения"
            trailingActionBar.actions: [
                Action {
                    iconName: "message-new"
                    text: "Новое сообщение"
                    visible: sections.selectedIndex === 1
                    onTriggered: stack.push(threadPage, {"remote": ""})
                }
            ]
            extension: Sections {
                id: sections
                anchors.left: parent.left
                anchors.bottom: parent.bottom
                model: ["Вызовы", "Сообщения"]
                selectedIndex: startOnMessages ? 1 : 0
            }
        }

        ListView {
            id: recentList
            visible: sections.selectedIndex === 0
            anchors.top: homeHeader.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            clip: true
            model: phone.recent

            header: Column {
                width: recentList.width
                topPadding: units.gu(1)
                spacing: units.gu(1)

                Repeater {
                    model: phone.calls
                    delegate: Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.margins: units.gu(1)
                        height: callColumn.height + units.gu(2)
                        radius: units.gu(1)
                        color: theme.palette.normal.foreground

                        Column {
                            id: callColumn
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            anchors.margins: units.gu(1)
                            spacing: units.gu(0.5)

                            Label {
                                text: modelData.stateText
                                textSize: Label.Small
                            }
                            Label {
                                width: parent.width
                                text: modelData.number
                                textSize: Label.Large
                                elide: Text.ElideRight
                            }
                            Row {
                                spacing: units.gu(1)
                                Button {
                                    visible: modelData.state === "incoming"
                                    text: "Ответить"
                                    color: root.accent
                                    onClicked: phone.answer(modelData.id)
                                }
                                Button {
                                    text: modelData.state === "incoming" ? "Отклонить" : "Завершить"
                                    color: root.alarm
                                    onClicked: phone.hangup(modelData.id)
                                }
                                Button {
                                    visible: modelData.state !== "incoming"
                                    text: phone.speaker ? "У уха" : "Динамик"
                                    onClicked: phone.setSpeaker(!phone.speaker)
                                }
                            }
                        }
                    }
                }

                TextField {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.margins: units.gu(1)
                    placeholderText: "Номер или код USSD"
                    inputMethodHints: Qt.ImhDialableCharactersOnly
                    text: root.dialNumber
                    onTextChanged: root.dialNumber = text
                    hasClearButton: true
                }

                Grid {
                    id: pad
                    anchors.horizontalCenter: parent.horizontalCenter
                    columns: 3
                    spacing: units.gu(0.5)
                    readonly property real keyWidth: Math.min((recentList.width - units.gu(3)) / 3, units.gu(14))

                    Repeater {
                        model: ["1", "2", "3", "4", "5", "6", "7", "8", "9", "*", "0", "#"]
                        delegate: AbstractButton {
                            width: pad.keyWidth
                            height: units.gu(5.5)
                            onClicked: root.dialNumber += modelData
                            onPressAndHold: if (modelData === "0") root.dialNumber += "+"

                            Rectangle {
                                anchors.fill: parent
                                radius: units.gu(0.75)
                                color: parent.pressed ? theme.palette.highlighted.foreground : theme.palette.normal.foreground
                            }
                            Label {
                                anchors.centerIn: parent
                                text: modelData
                                textSize: Label.Large
                            }
                        }
                    }
                }

                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: units.gu(1)

                    Button {
                        width: pad.keyWidth * 2
                        text: root.dialNumber.slice(-1) === "#" ? "Отправить код" : "Позвонить"
                        color: root.accent
                        enabled: root.dialNumber !== "" && phone.calls.length === 0
                        onClicked: {
                            if (root.dialNumber.slice(-1) === "#") {
                                root.ussdText = "Жду ответ оператора..."
                                phone.ussd(root.dialNumber)
                            } else {
                                phone.dial(root.dialNumber)
                            }
                        }
                    }
                    Button {
                        width: pad.keyWidth - units.gu(1)
                        text: "Стереть"
                        enabled: root.dialNumber !== ""
                        onClicked: root.dialNumber = root.dialNumber.slice(0, -1)
                    }
                }

                Label {
                    visible: root.noticeText !== ""
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.margins: units.gu(1)
                    text: root.noticeText
                    color: root.alarm
                    wrapMode: Text.Wrap
                }

                Rectangle {
                    visible: root.ussdText !== ""
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.margins: units.gu(1)
                    height: ussdLabel.height + units.gu(2)
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground

                    Label {
                        id: ussdLabel
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: units.gu(1)
                        text: root.ussdText
                        wrapMode: Text.Wrap
                    }
                }

                Label {
                    visible: phone.recent.length > 0
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.margins: units.gu(1)
                    text: "Последние вызовы"
                    font.weight: Font.DemiBold
                }
            }

            delegate: ListItem {
                height: units.gu(6.5)
                onClicked: root.dialNumber = modelData.number

                ListItemLayout {
                    anchors.fill: parent
                    title.text: modelData.number !== "" ? modelData.number : "Скрытый номер"
                    title.color: modelData.kind === "missed" ? root.alarm : theme.palette.normal.backgroundText
                    subtitle.text: modelData.kindText
                    Label {
                        SlotsLayout.position: SlotsLayout.Trailing
                        text: modelData.when
                        textSize: Label.Small
                    }
                }
            }
        }

        ListView {
            id: threadList
            visible: sections.selectedIndex === 1
            anchors.top: homeHeader.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            clip: true
            model: phone.threads

            Label {
                visible: threadList.count === 0
                anchors.centerIn: parent
                text: "Сообщений пока нет"
            }

            delegate: ListItem {
                height: units.gu(7.5)
                onClicked: {
                    phone.openThread(modelData.remote)
                    stack.push(threadPage, {"remote": modelData.remote})
                }

                ListItemLayout {
                    anchors.fill: parent
                    title.text: modelData.remote
                    title.font.weight: modelData.unread > 0 ? Font.Bold : Font.Normal
                    subtitle.text: modelData.preview
                    subtitle.maximumLineCount: 1
                    Label {
                        SlotsLayout.position: SlotsLayout.Trailing
                        text: modelData.when
                        textSize: Label.Small
                    }
                }
            }
        }
    }

    Component {
        id: threadPage

        Page {
            id: threadRoot
            property string remote: ""

            header: PageHeader {
                id: threadHeader
                title: threadRoot.remote !== "" ? threadRoot.remote : "Новое сообщение"
            }

            Component.onDestruction: phone.closeThread()

            TextField {
                id: toField
                visible: threadRoot.remote === ""
                anchors.top: threadHeader.bottom
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.margins: units.gu(1)
                placeholderText: "Номер"
                inputMethodHints: Qt.ImhDialableCharactersOnly
            }

            ListView {
                id: messageList
                anchors.top: toField.visible ? toField.bottom : threadHeader.bottom
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: composer.top
                clip: true
                spacing: units.gu(0.75)
                model: threadRoot.remote !== "" ? phone.messages : []
                onCountChanged: positionViewAtEnd()
                Component.onCompleted: positionViewAtEnd()

                delegate: Item {
                    width: messageList.width
                    height: bubble.height

                    Rectangle {
                        id: bubble
                        anchors.right: modelData.outgoing ? parent.right : undefined
                        anchors.left: modelData.outgoing ? undefined : parent.left
                        anchors.leftMargin: units.gu(1)
                        anchors.rightMargin: units.gu(1)
                        width: Math.max(bubbleText.contentWidth, bubbleInfo.contentWidth) + units.gu(2)
                        height: bubbleText.height + bubbleInfo.height + units.gu(1.5)
                        radius: units.gu(1)
                        color: modelData.outgoing ? theme.palette.highlighted.foreground : theme.palette.normal.foreground

                        Label {
                            id: bubbleText
                            x: units.gu(1)
                            y: units.gu(0.5)
                            width: messageList.width * 0.8
                            text: modelData.body
                            wrapMode: Text.Wrap
                        }
                        Label {
                            id: bubbleInfo
                            x: units.gu(1)
                            anchors.top: bubbleText.bottom
                            text: modelData.info
                            textSize: Label.XSmall
                            color: modelData.state === "failed" ? root.alarm : theme.palette.normal.backgroundSecondaryText
                        }
                    }
                }
            }

            Item {
                id: composer
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: bodyField.height + units.gu(2)

                TextArea {
                    id: bodyField
                    anchors.left: parent.left
                    anchors.right: sendButton.left
                    anchors.top: parent.top
                    anchors.margins: units.gu(1)
                    autoSize: true
                    maximumLineCount: 4
                    placeholderText: "Сообщение"
                }
                Button {
                    id: sendButton
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.margins: units.gu(1)
                    width: units.gu(11)
                    text: "Отправить"
                    color: root.accent
                    enabled: bodyField.text !== "" && (threadRoot.remote !== "" || toField.text !== "")
                    onClicked: {
                        if (threadRoot.remote === "") {
                            threadRoot.remote = toField.text
                            phone.openThread(threadRoot.remote)
                        }
                        phone.send(threadRoot.remote, bodyField.text)
                        bodyField.text = ""
                    }
                }
            }
        }
    }
}
