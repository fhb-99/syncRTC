import QtQuick
import QtQuick.Controls.impl as ControlsImpl
import QtQuick.Controls.Basic
import QtQuick.Layouts
import "../dialogs"

Item {
    id: root

    property var meetings
    property bool compact: false
    property bool connectionReady: true
    required property string uiFont
    property string avatar: ""
    property string joinError: ""

    signal joinMeetingRequested(string meetingId)
    signal createMeetingRequested(string title, string scheduledAt, string password)
    signal meetingCodeCopyRequested(string meetingCode)
    signal historyRequested()
    signal accountRequested()

    function submitMeetingId() {
        const code = meetingIdInput.text.trim()
        joinError = !code ? "请输入会议号" : !/^\d{6,12}$/.test(code) ? "会议号需为 6 至 12 位数字" : ""
        if (!joinError && connectionReady)
            joinMeetingRequested(code)
    }

    component ActionButton: Button {
        id: action
        property bool primary: false
        property bool outlined: false
        implicitHeight: 44
        leftPadding: 14
        rightPadding: 14
        font.pixelSize: 14
        font.family: root.uiFont
        font.weight: primary ? Font.DemiBold : Font.Normal
        icon.width: 16
        icon.height: 16
        palette.buttonText: !enabled ? "#828a95" : primary ? "white" : "#435368"
        icon.color: palette.buttonText
        contentItem: ControlsImpl.IconLabel {
            display: action.display
            spacing: 6
            icon: action.icon
            text: action.text
            font: action.font
            color: action.palette.buttonText
        }
        background: Rectangle {
            radius: 8
            color: !action.enabled ? "#f0f2f5" : action.primary
                   ? (action.down ? "#194ab4" : action.hovered ? "#2059cf" : "#2563eb")
                   : (action.down || action.hovered ? "#eff3f9" : "transparent")
            border.width: action.visualFocus ? 2 : action.outlined ? 1 : 0
            border.color: action.visualFocus ? "#2563eb" : "#cdd4dd"
        }
    }

    CreateMeetingDialog {
        id: createDialog
        onMeetingCreationRequested: function(title, scheduledAt, password) {
            if (root.connectionReady)
                root.createMeetingRequested(title, scheduledAt, password)
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: root.compact ? 20 : 46
        anchors.rightMargin: anchors.leftMargin
        anchors.topMargin: root.compact ? 16 : 36
        anchors.bottomMargin: 8
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Text {
                Layout.fillWidth: true
                text: "会议"
                color: "#192333"
                font.family: root.uiFont
                font.pixelSize: root.compact ? 25 : 29
                font.weight: Font.DemiBold
            }
            ActionButton {
                text: "创建会议"
                icon.source: "../icons/plus.svg"
                outlined: true
                enabled: root.connectionReady
                onClicked: createDialog.openForCreation()
            }
            ActionButton {
                visible: root.compact
                text: root.avatar
                Accessible.name: "账户菜单"
                implicitWidth: 44
                leftPadding: 0
                rightPadding: 0
                background: Rectangle {
                    anchors.centerIn: parent
                    width: 34; height: 34; radius: 17
                    color: "#eaf0fb"
                    border.color: parent.visualFocus ? "#2563eb" : "transparent"
                }
                onClicked: root.accountRequested()
            }
        }

        RowLayout {
            Layout.topMargin: root.compact ? 18 : 26
            Layout.fillWidth: true
            Layout.maximumWidth: 628
            spacing: 8
            TextField {
                id: meetingIdInput
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.preferredHeight: 46
                enabled: root.connectionReady
                placeholderText: "输入会议号"
                Accessible.name: "会议号"
                font.family: root.uiFont
                font.pixelSize: 15
                color: "#192333"
                placeholderTextColor: "#667385"
                verticalAlignment: TextInput.AlignVCenter
                leftPadding: 38; rightPadding: 12
                topPadding: 0; bottomPadding: 0
                inputMethodHints: Qt.ImhDigitsOnly
                onTextChanged: root.joinError = ""
                onAccepted: root.submitMeetingId()
                background: Rectangle {
                    radius: 8
                    color: meetingIdInput.activeFocus ? "white" : "#f7f9fc"
                    Image {
                        anchors.left: parent.left
                        anchors.leftMargin: 13
                        anchors.verticalCenter: parent.verticalCenter
                        width: 16
                        height: 16
                        source: "../icons/dialpad.svg"
                    }
                    border.width: meetingIdInput.activeFocus ? 2 : 1
                    border.color: root.joinError ? "#bc3542" : meetingIdInput.activeFocus ? "#2563eb" : "#cdd4dd"
                }
            }
            ActionButton {
                primary: true
                leftPadding: 18
                rightPadding: 18
                text: "加入会议"
                Layout.preferredHeight: 46
                enabled: root.connectionReady
                onClicked: root.submitMeetingId()
            }
        }

        Text {
            visible: root.joinError.length > 0
            Layout.topMargin: 4
            font.family: root.uiFont
            text: root.joinError
            color: "#bc3542"
            font.pixelSize: 13
        }

        RowLayout {
            Layout.topMargin: root.compact ? 24 : 38
            Layout.fillWidth: true
            Text {
                Layout.fillWidth: true
                text: "最近会议"
                color: "#192333"
                font.family: root.uiFont
                font.pixelSize: 18
                font.weight: Font.DemiBold
            }
            ActionButton {
                text: "历史会议"
                rightPadding: 4
                font.pixelSize: 13
                onClicked: root.historyRequested()
            }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: "#e2e6eb" }

        ListView {
            id: recentList
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: root.meetings
            ScrollBar.vertical: ScrollBar {}

            Label {
                anchors.centerIn: parent
                visible: recentList.count === 0
                font.family: root.uiFont
                text: root.meetings && root.meetings.recentMeetingsLoaded ? "还没有会议记录" : "正在加载最近会议…"
                color: "#667385"
                font.pixelSize: 14
            }

            delegate: Item {
                id: entry
                required property string title
                required property string meetingId
                required property string schedule
                required property string status
                width: recentList.width
                height: root.compact ? 76 : 80

                RowLayout {
                    anchors.fill: parent
                    spacing: root.compact ? 8 : 14
                    Rectangle {
                        readonly property bool ongoing: entry.status === "进行中"
                        implicitWidth: root.compact ? 36 : 40
                        implicitHeight: implicitWidth
                        radius: 10
                        color: ongoing ? "#e4f3ed" : "#f0f3f8"
                        ControlsImpl.IconLabel {
                            anchors.centerIn: parent
                            icon.source: parent.ongoing ? "../icons/home.svg" : "../icons/calendar.svg"
                            icon.color: parent.ongoing ? "#26735b" : "#64748b"
                            icon.width: 19
                            icon.height: 19
                        }
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: 3
                        Text {
                            Layout.fillWidth: true
                            text: entry.title
                            elide: Text.ElideRight
                            color: "#192333"
                            font.family: root.uiFont
                            font.pixelSize: 16
                            font.weight: Font.Medium
                        }
                        Item {
                            Layout.fillWidth: true
                            implicitHeight: Math.max(scheduleText.implicitHeight, statusText.implicitHeight)
                            Text {
                                id: scheduleText
                                // 时间可缩短，给会议状态留出完整宽度。
                                width: Math.min(implicitWidth, Math.max(0, parent.width - statusText.implicitWidth - 6))
                                font.family: root.uiFont
                                text: entry.schedule
                                elide: Text.ElideRight
                                color: "#606c7c"
                                font.pixelSize: 13
                            }
                            Text {
                                id: statusText
                                anchors.left: scheduleText.right
                                anchors.leftMargin: 6
                                text: "·  " + entry.status
                                font.family: root.uiFont
                                font.pixelSize: 13
                                color: "#606c7c"
                            }
                        }
                    }
                    ActionButton {
                        visible: entry.status === "进行中" || entry.status === "已预约"
                        enabled: root.connectionReady
                        text: "加入"
                        leftPadding: 9
                        rightPadding: 9
                        palette.buttonText: enabled ? "#305da5" : "#828a95"
                        Accessible.name: "加入" + entry.title
                        onClicked: root.joinMeetingRequested(entry.meetingId)
                    }
                    ActionButton {
                        text: "更多操作"
                        display: AbstractButton.IconOnly
                        icon.source: "../icons/more.svg"
                        implicitWidth: 44
                        leftPadding: 0
                        rightPadding: 0
                        Accessible.name: entry.title + "的更多操作"
                        onClicked: moreMenu.popup()
                        Menu {
                            id: moreMenu
                            font.family: root.uiFont
                            MenuItem {
                                text: "复制会议号  " + entry.meetingId
                                onTriggered: root.meetingCodeCopyRequested(entry.meetingId)
                            }
                        }
                    }
                }
                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: "#edf0f3" }
            }
        }
    }
}
