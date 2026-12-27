#include <QSignalSpy>
#include <QJsonDocument>
#include <QtTest>

#include "../src/controllers/meeting/realtimecontroller.h"

class MediaQualityReceiver : public QObject
{
    Q_OBJECT
public:
    QJsonObject lastQuality;

    Q_INVOKABLE bool applyMediaQuality(const QJsonObject &json)
    {
        lastQuality = json;
        return true;
    }
};

class RealtimeControllerTest : public QObject
{
    Q_OBJECT

private slots:
    void loginResponseRoutesToProfileController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        QSignalSpy profileReadySpy(&realtimeController, &RealtimeController::profileReady);

        QJsonObject response;
        response["error"] = ErrorCodes::SUCCESS;
        response["username"] = "测试用户";
        response["email"] = "tester@example.com";
        response["meetings"] = QJsonArray{
            QJsonObject{
                {"meeting_id", "100001"},
                {"title", "媒体转发服务评审"},
                {"schedule", "今天 14:00"},
                {"participant_count", 4},
                {"status", "in_progress"},
            },
        };
        realtimeController.slot_message_recv(AUTH_LOGIN_RESPONSE, response);

        QCOMPARE(currentUser.username(), QStringLiteral("测试用户"));
        QCOMPARE(currentUser.email(), QStringLiteral("tester@example.com"));
        QCOMPARE(realtimeController.meetingController()->rowCount(), 1);
        QCOMPARE(profileReadySpy.count(), 1);
    }

    void unknownMessageDoesNotChangeProfile()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        QSignalSpy profileReadySpy(&realtimeController, &RealtimeController::profileReady);

        realtimeController.slot_message_recv(ID_LOGIN_USER, QJsonObject{});

        QCOMPARE(currentUser.username(), QString());
        QCOMPARE(currentUser.email(), QString());
        QCOMPARE(profileReadySpy.count(), 0);
    }

    void mediaQualityUpdateRoutesToMediaController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        QCOMPARE(int(ID_MEDIA_QUALITY_UPDATE), 1050);
        QCOMPARE(int(ID_RESUME_MEETING_REQUEST), 1046);
        QCOMPARE(int(ID_HEARTBEAT_RESPONSE), 1049);
        MediaQualityReceiver receiver;
        realtimeController.setMediaController(&receiver);

        realtimeController.slot_message_recv(ID_MEDIA_QUALITY_UPDATE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"rtt_ms", 70.0},
            {"sample_sequence", 2},
        });

        QCOMPARE(receiver.lastQuality.value("meeting_id").toString(),
                 QStringLiteral("100001"));
        QCOMPARE(receiver.lastQuality.value("rtt_ms").toDouble(), 70.0);
    }

    void aiQuestionSendsWithoutMeetingContextAndRoutesAnswer()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        QSignalSpy sendSpy(TcpMgr::GetInstance().get(), &TcpMgr::signal_send_data);
        QSignalSpy answerSpy(&realtimeController, &RealtimeController::aiAnswerReceived);
        QSignalSpy finishedSpy(&realtimeController, &RealtimeController::aiRequestFinished);

        realtimeController.askAiQuestion(QStringLiteral("项目的下一步是什么？"));

        QCOMPARE(sendSpy.count(), 1);
        const QList<QVariant> requestArguments = sendSpy.takeFirst();
        QCOMPARE(requestArguments.at(0).toInt(), static_cast<int>(ID_AI_ASK_REQUEST));
        const QJsonObject request = QJsonDocument::fromJson(
            requestArguments.at(1).toByteArray()).object();
        QCOMPARE(request.value(QStringLiteral("question")).toString(),
                 QStringLiteral("项目的下一步是什么？"));
        QVERIFY(!request.contains(QStringLiteral("meeting_id")));

        realtimeController.slot_message_recv(ID_AI_ASK_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"answer", "先确认接口契约，再做联调。"},
        });

        QCOMPARE(answerSpy.count(), 1);
        QCOMPARE(answerSpy.takeFirst().at(0).toString(),
                 QStringLiteral("先确认接口契约，再做联调。"));
        QCOMPARE(finishedSpy.count(), 1);
    }

    void createMeetingResponseRefreshesRecentMeetings()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);

        const QJsonObject response{
            {"error", ErrorCodes::SUCCESS},
            {"meetings", QJsonArray{
                QJsonObject{
                    {"meeting_code", "200001"},
                    {"title", "产品需求评审会"},
                    {"scheduled_at", "2026-07-24 14:30"},
                    {"participant_count", 1},
                    {"status", "scheduled"},
                },
            }},
        };

        realtimeController.slot_message_recv(ID_CREATE_MEETING_RESPONSE, response);

        QCOMPARE(realtimeController.meetingController()->rowCount(), 1);
        const QModelIndex first = realtimeController.meetingController()->index(0, 0);
        QCOMPARE(realtimeController.meetingController()
                     ->data(first, MeetingController::MeetingIdRole)
                     .toString(),
                 QStringLiteral("200001"));
    }

    void failedCreateMeetingResponseDoesNotTriggerLoginFailure()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        QSignalSpy loginFailedSpy(&realtimeController, &RealtimeController::loginFailed);

        realtimeController.slot_message_recv(
            ID_CREATE_MEETING_RESPONSE, QJsonObject{{"error", ErrorCodes::ERROR_MYSQL}});

        QCOMPARE(loginFailedSpy.count(), 0);
        QCOMPARE(realtimeController.meetingController()->rowCount(), 0);
    }

    void successfulJoinResponseForwardsMeetingInfo()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();
        QSignalSpy joinSucceededSpy(meetingController, &MeetingController::joinMeetingSucceeded);

        meetingController->requestJoinMeeting(QStringLiteral("75231032"));
        realtimeController.slot_message_recv(ID_JOIN_MEETING_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"meeting_code", "75231032"},
            {"status", "scheduled"},
            {"role", "participant"},
            {"members", QJsonArray{1, 2}},
        });

        QCOMPARE(joinSucceededSpy.count(), 1);
        const QList<QVariant> arguments = joinSucceededSpy.takeFirst();
        QCOMPARE(arguments.at(0).toString(), QStringLiteral("75231032"));
        QCOMPARE(arguments.at(1).toString(), QStringLiteral("100001"));
        QCOMPARE(arguments.at(2).toString(), QStringLiteral("scheduled"));
        QCOMPARE(arguments.at(3).toString(), QStringLiteral("participant"));
        const QVariantList expectedMembers{1, 2};
        QCOMPARE(arguments.at(4).toList(), expectedMembers);
    }

    void rejectedJoinResponseDoesNotAllowMeetingEntry()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();
        QSignalSpy joinSucceededSpy(meetingController, &MeetingController::joinMeetingSucceeded);
        QSignalSpy joinFailedSpy(meetingController, &MeetingController::joinMeetingFailed);

        meetingController->requestJoinMeeting(QStringLiteral("75231032"));
        realtimeController.slot_message_recv(
            ID_JOIN_MEETING_RESPONSE, QJsonObject{{"error", ErrorCodes::ERROR_MEETING_FULL}});

        QCOMPARE(joinSucceededSpy.count(), 0);
        QCOMPARE(joinFailedSpy.count(), 1);
        QCOMPARE(joinFailedSpy.takeFirst().at(0).toInt(),
                 static_cast<int>(ErrorCodes::ERROR_MEETING_FULL));
    }

    void memberJoinedNotificationUpdatesCurrentMeetingMembers()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();
        QSignalSpy membersChangedSpy(meetingController, &MeetingController::meetingMembersChanged);

        meetingController->requestJoinMeeting(QStringLiteral("75231032"));
        realtimeController.slot_message_recv(ID_JOIN_MEETING_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"meeting_code", "75231032"},
            {"status", "scheduled"},
            {"role", "participant"},
            {"members", QJsonArray{QJsonObject{
                {"user_id", 1}, {"name", "当前用户"}, {"is_self", true},
            }}},
        });
        membersChangedSpy.clear();

        const QJsonObject notification{
            {"meeting_id", "100001"},
            {"member", QJsonObject{
                {"user_id", 2}, {"name", "新成员"}, {"is_self", false},
            }},
        };
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_JOINED, notification);

        QCOMPARE(membersChangedSpy.count(), 1);
        QCOMPARE(meetingController->currentMeetingMembers().size(), 2);
        QCOMPARE(meetingController->currentMeetingMembers().at(1).toMap().value("user_id").toString(),
                 QStringLiteral("2"));

        // 重复推送不应让同一成员在客户端列表中出现两次。
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_JOINED, notification);
        QCOMPARE(membersChangedSpy.count(), 1);
        QCOMPARE(meetingController->currentMeetingMembers().size(), 2);

        membersChangedSpy.clear();
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_RECONNECTING, QJsonObject{
            {"meeting_id", "100001"},
            {"user_id", 2},
            {"room_state", "reconnecting"},
        });
        QCOMPARE(membersChangedSpy.count(), 1);
        QCOMPARE(meetingController->currentMeetingMembers().at(1).toMap().value("room_state").toString(),
                 QStringLiteral("reconnecting"));

        // 重复的重连中通知不应产生额外 UI 刷新。
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_RECONNECTING, QJsonObject{
            {"meeting_id", "100001"},
            {"user_id", 2},
            {"room_state", "reconnecting"},
        });
        QCOMPARE(membersChangedSpy.count(), 1);

        membersChangedSpy.clear();
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_RECONNECTED, QJsonObject{
            {"meeting_id", "100001"},
            {"user_id", 2},
            {"room_state", "active"},
        });
        QCOMPARE(membersChangedSpy.count(), 1);
        QCOMPARE(meetingController->currentMeetingMembers().at(1).toMap().value("room_state").toString(),
                 QStringLiteral("active"));

        realtimeController.slot_message_recv(ID_MEETING_MEMBER_RECONNECTING, QJsonObject{
            {"meeting_id", "100001"},
            {"user_id", 2},
            {"room_state", "reconnecting"},
        });
        QCOMPARE(membersChangedSpy.count(), 2);

        membersChangedSpy.clear();
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_TIMEOUT_LEFT, QJsonObject{
            {"meeting_id", "100001"},
            {"user_id", 2},
        });

        QCOMPARE(membersChangedSpy.count(), 1);
        QCOMPARE(meetingController->currentMeetingMembers().size(), 1);

        // 重复或乱序的离会通知不应影响当前成员列表。
        realtimeController.slot_message_recv(ID_MEETING_MEMBER_LEFT, QJsonObject{
            {"meeting_id", "100001"},
            {"user_id", 2},
        });
        QCOMPARE(membersChangedSpy.count(), 1);
        QCOMPARE(meetingController->currentMeetingMembers().size(), 1);
    }

    void startMeetingResponseAndNotificationReachMeetingController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();
        QSignalSpy startSucceededSpy(meetingController, &MeetingController::startMeetingSucceeded);
        QSignalSpy startedSpy(meetingController, &MeetingController::meetingStarted);

        meetingController->requestStartMeeting(QStringLiteral("100001"));
        realtimeController.slot_message_recv(ID_START_MEETING_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"status", "in_progress"},
        });
        realtimeController.slot_message_recv(ID_MEETING_STARTED, QJsonObject{
            {"meeting_id", "100001"},
            {"status", "in_progress"},
        });

        QCOMPARE(startSucceededSpy.count(), 1);
        QCOMPARE(startSucceededSpy.takeFirst().at(0).toString(), QStringLiteral("100001"));
        QCOMPARE(startedSpy.count(), 1);
        QCOMPARE(startedSpy.takeFirst().at(0).toString(), QStringLiteral("100001"));
    }

    void leaveMeetingResponseReachesMeetingController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();
        QSignalSpy leaveSucceededSpy(meetingController, &MeetingController::leaveMeetingSucceeded);

        meetingController->requestLeaveMeeting(QStringLiteral("100001"));
        realtimeController.slot_message_recv(ID_LEAVE_MEETING_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
        });

        QCOMPARE(leaveSucceededSpy.count(), 1);
        QCOMPARE(leaveSucceededSpy.takeFirst().at(0).toString(), QStringLiteral("100001"));
    }

    void endMeetingResponseAndNotificationReachMeetingController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();
        QSignalSpy endSucceededSpy(meetingController, &MeetingController::endMeetingSucceeded);
        QSignalSpy endedSpy(meetingController, &MeetingController::meetingEnded);

        meetingController->requestEndMeeting(QStringLiteral("100001"));
        realtimeController.slot_message_recv(ID_END_MEETING_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"status", "ended"},
        });
        realtimeController.slot_message_recv(ID_MEETING_ENDED, QJsonObject{
            {"meeting_id", "100001"},
            {"status", "ended"},
        });

        QCOMPARE(endSucceededSpy.count(), 1);
        QCOMPARE(endSucceededSpy.takeFirst().at(0).toString(), QStringLiteral("100001"));
        QCOMPARE(endedSpy.count(), 1);
        QCOMPARE(endedSpy.takeFirst().at(0).toString(), QStringLiteral("100001"));
    }

    void meetingChatMessagesReachChatController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        ChatController *chatController = realtimeController.chatController();
        chatController->setActiveMeetingId("100001");

        chatController->sendGroupMessage("100001", "我的消息");
        const QString clientMsgId = chatController->data(
            chatController->index(0, 0), ChatController::ClientMsgIdRole).toString();
        realtimeController.slot_message_recv(ID_SEND_MEETING_MESSAGE_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"message_id", "server-mine"},
            {"client_msg_id", clientMsgId},
            {"meeting_id", "100001"},
            {"chat_type", "group"},
            {"sender_user_id", 6},
            {"sender_name", "我"},
            {"receiver_user_id", QJsonValue(QJsonValue::Null)},
            {"content", "我的消息"},
            {"created_at", "10:29"},
        });

        QCOMPARE(chatController->data(chatController->index(0, 0), ChatController::DeliveryStateRole).toString(),
                 QStringLiteral("sent"));

        realtimeController.slot_message_recv(ID_MEETING_MESSAGE_PUSH, QJsonObject{
            {"message_id", "server-1"},
            {"client_msg_id", "remote-1"},
            {"meeting_id", "100001"},
            {"chat_type", "group"},
            {"sender_user_id", 7},
            {"sender_name", "测试用户"},
            {"receiver_user_id", QJsonValue(QJsonValue::Null)},
            {"content", "大家好"},
            {"created_at", "10:30"},
        });

        QCOMPARE(chatController->rowCount(), 2);
        QCOMPARE(chatController->data(chatController->index(1, 0), ChatController::ContentRole).toString(),
                 QStringLiteral("大家好"));
    }

    void groupHistoryResponseReachesChatController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        ChatController *chatController = realtimeController.chatController();
        chatController->setActiveMeetingId("100001");

        realtimeController.slot_message_recv(ID_GET_MEETING_GROUP_MESSAGES_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"messages", QJsonArray{
                QJsonObject{
                    {"message_id", "21"},
                    {"client_msg_id", "history-group-1"},
                    {"meeting_id", "100001"},
                    {"chat_type", "group"},
                    {"sender_user_id", 8},
                    {"sender_name", "tester"},
                    {"receiver_user_id", QJsonValue(QJsonValue::Null)},
                    {"content", "history message"},
                    {"created_at", "2026-08-02 10:35:00.000"},
                    {"is_mine", false},
                },
            }},
        });

        QCOMPARE(chatController->rowCount(), 1);
        QCOMPARE(chatController->data(chatController->index(0, 0), ChatController::ContentRole).toString(),
                 QStringLiteral("history message"));
    }

    void privateHistoryResponseReachesChatController()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        ChatController *chatController = realtimeController.chatController();
        chatController->setActiveMeetingId("100001");

        realtimeController.slot_message_recv(ID_GET_MEETING_PRIVATE_MESSAGES_RESPONSE, QJsonObject{
            {"error", ErrorCodes::SUCCESS},
            {"meeting_id", "100001"},
            {"peer_user_id", 9},
            {"limit", 50},
            {"messages", QJsonArray{
                QJsonObject{
                    {"message_id", "22"},
                    {"client_msg_id", "history-private-1"},
                    {"meeting_id", "100001"},
                    {"chat_type", "private"},
                    {"sender_user_id", 9},
                    {"sender_name", "tester"},
                    {"receiver_user_id", 6},
                    {"content", "private history message"},
                    {"created_at", "2026-08-02 10:36:00.000"},
                    {"is_mine", false},
                },
            }},
        });

        QCOMPARE(chatController->rowCount(), 1);
        QCOMPARE(chatController->data(chatController->index(0, 0), ChatController::ContentRole).toString(),
                 QStringLiteral("private history message"));
    }

    void historyMeetingResponseKeepsRecentMeetingsIntact()
    {
        CurrentUserState currentUser;
        RealtimeController realtimeController(&currentUser);
        MeetingController *meetingController = realtimeController.meetingController();

        QVERIFY(meetingController->applyRecentMeeting(QJsonArray{
            QJsonObject{
                {"meeting_code", "100001"},
                {"title", "首页最近会议"},
                {"schedule", "今天 14:00"},
                {"participant_count", 4},
                {"status", "in_progress"},
            },
        }));

        const QJsonObject response{
            {"error", ErrorCodes::SUCCESS},
            {"meetings", QJsonArray{
                QJsonObject{
                    {"meeting_code", "300001"},
                    {"title", "客户端复盘会"},
                    {"creator_display_name", "张三"},
                    {"creator_avatar_url", "https://example.com/avatar-1.png"},
                    {"started_at", "2026-07-23 16:00"},
                    {"ended_at", "2026-07-23 17:15"},
                },
                QJsonObject{
                    {"meeting_code", "300002"},
                    {"title", "项目周会"},
                    {"creator_display_name", "李四"},
                    {"creator_avatar_url", ""},
                    {"started_at", "2026-07-21 10:00"},
                    {"ended_at", "2026-07-21 11:00"},
                },
            }},
        };

        realtimeController.slot_message_recv(ID_PAST_MEETING_RESPONSE, response);

        QCOMPARE(meetingController->rowCount(), 1);
        const QModelIndex first = meetingController->index(0, 0);
        QCOMPARE(meetingController->data(first, MeetingController::MeetingIdRole)
                     .toString(),
                 QStringLiteral("100001"));
        QCOMPARE(meetingController->historyMeetings().size(), 2);
        const QVariantMap firstHistory = meetingController->historyMeetings().first().toMap();
        QCOMPARE(firstHistory.value("meetingCode").toString(),
                 QStringLiteral("300001"));
        QCOMPARE(firstHistory.value("creatorName").toString(), QStringLiteral("张三"));
        QCOMPARE(firstHistory.value("creatorAvatarUrl").toString(),
                 QStringLiteral("https://example.com/avatar-1.png"));
        QCOMPARE(firstHistory.value("startedAt").toString(), QStringLiteral("2026-07-23 16:00"));
        QCOMPARE(firstHistory.value("endedAt").toString(), QStringLiteral("2026-07-23 17:15"));
        QCOMPARE(meetingController->historyMeetings().at(1).toMap()
                     .value("meetingCode").toString(),
                 QStringLiteral("300002"));
    }
};

QTEST_MAIN(RealtimeControllerTest)

#include "realtimecontroller_test.moc"
