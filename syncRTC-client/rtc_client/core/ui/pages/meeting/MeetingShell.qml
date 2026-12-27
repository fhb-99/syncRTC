import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Basic as Basic
import QtQuick.Controls.impl as ControlsImpl
import QtQuick.Layouts
import "hub"
import "room"
import "dialogs"

Item {
    id: root

    // 登录后直接绑定 C++ 注入的 currentUser，资料更新时各子页会自动刷新。
    property string previewUsername: ""
    property string previewEmail: ""
    readonly property string username: currentUser.username.length > 0 ? currentUser.username : previewUsername
    readonly property string email: currentUser.email.length > 0 ? currentUser.email : previewEmail
    property string currentSection: "home"
    property string toastMessage: ""
    property bool inMeeting: false
    property string activeMeetingId: ""
    property string activeMeetingCode: ""
    property string activeMeetingStatus: "scheduled"
    property string activeMeetingRole: "participant"
    property var activeMeetingMembers: []
    property var chatControllerRef: chatController
    property var mediaControllerRef: mediaController
    readonly property var recovery: realtimeController.recoveryController

    function avatarText() {
        var name = username.trim()
        return name.length > 0 ? name.charAt(0).toUpperCase() : "U"
    }

    function showToast(message) {
        toastMessage = message
        toastTimer.restart()
    }

    function normalizeMeetingStatus(status) {
        var value = String(status || "").toLowerCase()
        if (value === "in_progress" || value === "1" || value === "进行中")
            return "in_progress"
        if (value === "ended" || value === "2" || value === "已结束")
            return "ended"
        return "scheduled"
    }

    function normalizeMeetingRole(role) {
        var value = String(role || "").toLowerCase()
        return value === "host" || value === "creator" || value === "co_host" ? "host" : "participant"
    }

    function payloadValue(payload, key, fallback) {
        return payload && payload[key] !== undefined && payload[key] !== null ? payload[key] : fallback
    }

    function enterMeeting(payload, meetingId, status, role, members) {
        var info = typeof payload === "object" && payload !== null ? payload : null
        var code = info ? payloadValue(info, "meeting_code", payloadValue(info, "meetingCode", "")) : payload
        var id = info ? payloadValue(info, "meeting_id", payloadValue(info, "meetingId", code)) : (meetingId || code)

        activeMeetingId = String(id || code || "")
        activeMeetingCode = String(code || activeMeetingId)
        activeMeetingStatus = normalizeMeetingStatus(info ? payloadValue(info, "status", status) : status)
        activeMeetingRole = normalizeMeetingRole(info ? payloadValue(info, "role", role) : role)
        activeMeetingMembers = members || []
        chatControllerRef.setActiveMeetingId(activeMeetingId)
        inMeeting = true
    }

    function leaveMeeting() {
        if (mediaControllerRef)
            mediaControllerRef.requestStopAll()
        chatControllerRef.setActiveMeetingId("")
        inMeeting = false
        activeMeetingId = ""
        activeMeetingCode = ""
        activeMeetingStatus = "scheduled"
        activeMeetingRole = "participant"
        activeMeetingMembers = []
    }

    function requestLeaveMeeting(meetingId) {
        meetingController.requestLeaveMeeting(meetingId)
    }

    function requestStartMeeting(meetingId) {
        meetingController.requestStartMeeting(meetingId)
    }

    function requestEndMeeting(meetingId) {
        meetingController.requestEndMeeting(meetingId)
    }

    function applyMeetingStarted(meetingId) {
        if (meetingId === undefined || String(meetingId) === root.activeMeetingId)
            root.activeMeetingStatus = "in_progress"
    }

    function applyMeetingEnded(meetingId) {
        if (meetingId === undefined || String(meetingId) === root.activeMeetingId) {
            if (mediaControllerRef)
                mediaControllerRef.requestStopAll()
            root.activeMeetingStatus = "ended"
        }
    }

    Connections {
        target: meetingController

        // 只有 MeetingController 完成回包校验后，才允许切换到会议页。
        function onJoinMeetingSucceeded(meetingCode) {
            root.enterMeeting(
                        meetingCode,
                        arguments.length > 1 ? arguments[1] : "",
                        arguments.length > 2 ? arguments[2] : "scheduled",
                        arguments.length > 3 ? arguments[3] : "participant",
                        arguments.length > 4 ? arguments[4] : [])
        }

        // 入会被服务端拒绝时保留在首页，并显示服务端错误码供后续文案映射。
        function onMeetingRestored(meetingId, status, role, members) {
            if (String(meetingId) !== root.activeMeetingId) return
            root.activeMeetingStatus = status
            root.activeMeetingRole = role
            root.activeMeetingMembers = members
            root.showToast("会议状态已恢复；音视频请重新开启")
        }

        function onJoinMeetingFailed(error) {
            root.showToast("加入会议失败（错误码：" + error + "）")
        }

        function onStartMeetingSucceeded(meetingId) {
            root.applyMeetingStarted(meetingId)
        }

        function onStartMeetingFailed(error) {
            root.showToast("开始会议失败（错误码：" + error + "）")
        }

        function onMeetingStarted(meetingId) {
            root.applyMeetingStarted(meetingId)
        }

        function onLeaveMeetingSucceeded(meetingId) {
            if (String(meetingId) === root.activeMeetingId)
                root.leaveMeeting()
        }

        function onLeaveMeetingFailed(error) {
            root.showToast("离开会议失败（错误码：" + error + "）")
        }

        function onEndMeetingSucceeded(meetingId) {
            root.applyMeetingEnded(meetingId)
        }

        function onEndMeetingFailed(error) {
            root.showToast("结束会议失败（错误码：" + error + "）")
        }

        function onMeetingEnded(meetingId) {
            root.applyMeetingEnded(meetingId)
        }

        // 当前会议收到新人加入通知后，用控制器维护后的完整列表刷新成员面板。
        function onMeetingMembersChanged(meetingId, members) {
            if (String(meetingId) === root.activeMeetingId)
                root.activeMeetingMembers = members
        }
    }

    Connections {
        target: root.chatControllerRef

        // 发送失败时消息已标记为 failed，这里只补充一次用户可见提示。
        function onMessageSendFailed(clientMsgId, error) {
            root.showToast("发送聊天失败（错误码：" + error + "）")
        }

        function onGroupHistoryLoadFailed(error) {
            root.showToast("加载群聊历史失败（错误码：" + error + "）")
        }

        function onPrivateHistoryLoadFailed(peerUserId, error) {
            void(peerUserId)
            root.showToast("加载私聊历史失败（错误码：" + error + "）")
        }
    }

    Connections {
        target: root.mediaControllerRef

        function onMediaError(message) {
            root.showToast(message)
        }
    }

    Connections {
        target: root.recovery
        function onRecoveryFailed(reason) { root.showToast(reason) }
    }

    Rectangle {
        z: 100
        anchors.top: parent.top
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(parent.width - 32, 620)
        height: recoveryRow.implicitHeight + 20
        radius: 8
        color: "#fff3cd"
        visible: root.recovery.statusText.length > 0
        RowLayout {
            id: recoveryRow
            anchors.fill: parent
            anchors.margins: 10
            Label {
                text: root.recovery.statusText
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Button {
                text: "重新登录"
                visible: !root.recovery.recovering && !root.recovery.ready
                onClicked: root.reloginRequested()
            }
        }
    }
    signal reloginRequested()

    function sectionIndex() {
        if (currentSection === "history")
            return 1
        if (currentSection === "contacts")
            return 2
        if (currentSection === "assistant")
            return 3
        if (currentSection === "settings")
            return 4
        return 0
    }

    onCurrentSectionChanged: {
        if (currentSection === "history")
            meetingController.requestHistoryMeetings()
        if (currentSection === "contacts")
            contactsPage.contactsPageEntered()
    }

    // Windows 显式选择中文界面字体，避免中西文分别落到不同风格的默认字体。
    readonly property string uiFont: Qt.platform.os === "windows" ? "Microsoft YaHei UI" : Qt.application.font.family
    readonly property bool compact: width < 760

    ListModel {
        id: mainNav
        ListElement { key: "home"; title: "会议" }
        ListElement { key: "contacts"; title: "通讯录" }
        ListElement { key: "assistant"; title: "AI 助手" }
    }

    component NavButton: Basic.Button {
        id: nav
        required property string section
        property bool bottomTab: false
        readonly property bool selected: root.currentSection === section
                || (section === "home" && root.currentSection === "history")
        font.pixelSize: bottomTab ? 12 : 15
        font.family: root.uiFont
        font.weight: selected ? Font.DemiBold : Font.Normal
        display: bottomTab ? AbstractButton.TextUnderIcon : AbstractButton.TextBesideIcon
        icon.source: "icons/" + section + ".svg"
        icon.width: 20
        icon.height: 20
        icon.color: selected ? "#2459b5" : "#526174"
        palette.buttonText: selected ? "#2459b5" : "#344154"
        spacing: bottomTab ? 3 : 10
        implicitHeight: bottomTab ? 56 : 44
        leftPadding: bottomTab ? 0 : 14
        contentItem: ControlsImpl.IconLabel {
            spacing: nav.spacing
            display: nav.display
            icon: nav.icon
            text: nav.text
            font: nav.font
            color: nav.palette.buttonText
            alignment: nav.bottomTab ? Qt.AlignCenter : Qt.AlignLeft | Qt.AlignVCenter
        }
        background: Rectangle {
            radius: 8
            color: !nav.bottomTab && nav.selected ? "#e6edf7" : nav.hovered || nav.down ? "#eef1f6" : "transparent"
            Rectangle {
                visible: nav.bottomTab && nav.selected
                anchors.horizontalCenter: parent.horizontalCenter
                width: 22
                height: 3
                radius: 1.5
                color: "#3562b9"
            }
            border.width: nav.visualFocus ? 2 : 0
            border.color: "#2563eb"
        }
        onClicked: root.currentSection = section
    }

    Rectangle { anchors.fill: parent; color: "white" }

    RowLayout {
        anchors.fill: parent
        anchors.bottomMargin: mobileBar.visible ? mobileBar.height : 0
        spacing: 0
        visible: !root.inMeeting

        Rectangle {
            visible: !root.compact
            Layout.fillHeight: true
            Layout.preferredWidth: 196
            color: "#f6f7f9"

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 14
                spacing: 4
                RowLayout {
                    Layout.leftMargin: 8
                    Layout.topMargin: 14
                    Layout.bottomMargin: 24
                    spacing: 9
                    Rectangle {
                        implicitWidth: 32
                        implicitHeight: 32
                        radius: 9
                        color: "#294c87"
                        ControlsImpl.IconLabel {
                            anchors.centerIn: parent
                            icon.source: "icons/home.svg"
                            icon.width: 21
                            icon.height: 21
                            icon.color: "white"
                        }
                    }
                    Text {
                        text: "SyncRTC"
                        font.family: root.uiFont
                        font.pixelSize: 20
                        font.weight: Font.DemiBold
                        color: "#202e42"
                    }
                }
                Repeater {
                    model: mainNav
                    NavButton {
                        required property string key
                        required property string title
                        Layout.fillWidth: true
                        section: key
                        text: title
                    }
                }
                Item { Layout.fillHeight: true }
                NavButton { Layout.fillWidth: true; section: "settings"; text: "设置" }
                Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: "#e0e4e9" }
                Basic.Button {
                    id: profileButton
                    Layout.fillWidth: true
                    implicitHeight: 52
                    Accessible.name: "个人资料"
                    leftPadding: 10
                    contentItem: RowLayout {
                        spacing: 8
                        Rectangle {
                            implicitWidth: 32; implicitHeight: 32; radius: 16
                            color: "#e2eafa"
                            Text { anchors.centerIn: parent; text: root.avatarText(); color: "#29508a"; font.family: root.uiFont; font.weight: Font.Medium }
                        }
                        Text {
                            Layout.fillWidth: true
                            text: root.username || "个人资料"
                            font.family: root.uiFont
                            elide: Text.ElideRight
                            color: "#344154"
                            font.pixelSize: 14
                        }
                    }
                    background: Rectangle {
                        radius: 8
                        color: profileButton.hovered || profileButton.down ? "#ebedf1" : "transparent"
                        border.width: profileButton.visualFocus ? 2 : 0
                        border.color: "#2563eb"
                    }
                    onClicked: profileDialog.open()
                }
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            StackLayout {
                anchors.fill: parent
                currentIndex: root.sectionIndex()

                MeetingHomePage {
                    id: homePage
                    connectionReady: root.recovery.ready
                    compact: root.compact
                    uiFont: root.uiFont
                    avatar: root.avatarText()
                    onAccountRequested: accountMenu.popup(homePage, homePage.width - accountMenu.width - 16, 56)
                    onHistoryRequested: root.currentSection = "history"
                    // 最近会议由 C++ MeetingController 提供，模型重置会自动刷新 ListView。
                    meetings: meetingController
                    onJoinMeetingRequested: function(meetingId) {
                        // 仅提交入会申请；收到服务端成功回包后再进入会议页。
                        meetingController.requestJoinMeeting(meetingId)
                    }
                    // 表单校验交给弹窗，QML 不直接伪造创建成功或修改会议列表。
                    onCreateMeetingRequested: function(title, scheduledAt, password) {
                        meetingController.requestCreateMeeting(title, scheduledAt, password)
                    }
                    onMeetingCodeCopyRequested: function(meetingCode) {
                        if (meetingController.copyMeetingCode(meetingCode))
                            root.showToast("会议号 " + meetingCode + " 已复制")
                    }
                }

                MeetingHistoryPage {
                    meetings: meetingController.historyMeetings
                }

                ContactsPage {
                    id: contactsPage

                    onDemonstrationAction: function(message) {
                        root.showToast(message)
                    }
                }

                AiAssistantPage {
                    onDemonstrationAction: function(message) {
                        root.showToast(message)
                    }
                }

                SettingsPage {
                    username: root.username
                    email: root.email
                    onDemonstrationAction: function(message) {
                        root.showToast(message)
                    }
                }
            }
        }
    }

    Rectangle {
        id: mobileBar
        visible: root.compact && !root.inMeeting && !Qt.inputMethod.visible
        anchors.bottom: parent.bottom
        width: parent.width
        height: 64
        color: "white"
        Rectangle { width: parent.width; height: 1; color: "#e0e4e9" }
        RowLayout {
            anchors.fill: parent
            anchors.margins: 4
            spacing: 4
            Repeater {
                model: mainNav
                NavButton {
                    required property string key
                    required property string title
                    Layout.fillWidth: true
                    Layout.preferredWidth: 1
                    bottomTab: true
                    section: key
                    text: title
                }
            }
        }
    }

    Basic.Menu {
        id: accountMenu
        font.family: root.uiFont
        Basic.MenuItem { text: "个人资料"; onTriggered: profileDialog.open() }
        Basic.MenuItem { text: "设置"; onTriggered: root.currentSection = "settings" }
    }

    Rectangle {
        id: toast

        visible: root.toastMessage.length > 0
        z: 2
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: (mobileBar.visible ? mobileBar.height : 0) + 16
        width: Math.min(parent.width - 16, 520, toastLabel.implicitWidth + 40)
        height: 44
        radius: 8
        color: "#0f172a"

        Text {
            id: toastLabel

            anchors.centerIn: parent
            width: parent.width - 32
            text: root.toastMessage
            color: "#ffffff"
            font.pixelSize: 13
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
        }
    }

    Timer {
        id: toastTimer

        interval: 2600
        repeat: false
        onTriggered: root.toastMessage = ""
    }

    UserProfileDialog {
        id: profileDialog

        username: root.username
        email: root.email
    }

    MeetingRoomPage {
        connectionReady: root.recovery.ready
        z: 10
        anchors.fill: parent
        visible: root.inMeeting
        meetingId: root.activeMeetingId
        meetingCode: root.activeMeetingCode
        status: root.activeMeetingStatus
        role: root.activeMeetingRole
        username: root.username
        members: root.activeMeetingMembers
        chatController: root.chatControllerRef
        mediaController: root.mediaControllerRef
        onOpenMicrophoneRequested: {
            if (root.mediaControllerRef)
                root.mediaControllerRef.requestOpenMicrophone()
        }
        onCloseMicrophoneRequested: {
            if (root.mediaControllerRef)
                root.mediaControllerRef.requestCloseMicrophone()
        }
        onOpenCameraRequested: function(meetingId) {
            if (root.mediaControllerRef)
                root.mediaControllerRef.requestOpenCamera(meetingId)
        }
        onCloseCameraRequested: function(meetingId) {
            if (root.mediaControllerRef)
                root.mediaControllerRef.requestCloseCamera(meetingId)
        }
        onStartMeetingRequested: function(meetingId) {
            root.requestStartMeeting(meetingId)
        }
        onEndMeetingRequested: function(meetingId) {
            root.requestEndMeeting(meetingId)
        }
        // 会议已结束时，返回主界面只清理本地会议页面状态，不再请求服务端离会。
        onReturnRequested: root.leaveMeeting()
        onLeaveRequested: root.requestLeaveMeeting(root.activeMeetingId)
    }
}
