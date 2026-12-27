import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

Kirigami.AbstractApplicationWindow {
    id: window
    visible: true
    visibility: Window.FullScreen
    title: "Set up Debian"

    property int step: 0
    property bool dark: false
    readonly property var titles: ["Welcome to Debian", "Keyboard", "Time zone", "Your account", "Appearance"]
    readonly property bool ready: step !== 3 || (setup.validUserName(user.text) && password.text.length > 0 && password.text === again.text)

    component Picker: ColumnLayout {
        id: picker
        property var entries
        property int current
        property string role: ""
        spacing: Kirigami.Units.largeSpacing
        function label(e) { return role ? e[role] : e.replace(/_/g, " ") }
        Kirigami.SearchField {
            id: search
            Layout.fillWidth: true
            focusSequence: ""
            autoAccept: true
        }
        QQC2.ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            background: Rectangle {
                color: Kirigami.Theme.backgroundColor
                border.color: Kirigami.ColorUtils.linearInterpolation(Kirigami.Theme.backgroundColor, Kirigami.Theme.textColor, 0.2)
                radius: Kirigami.Units.cornerRadius
                Kirigami.Theme.colorSet: Kirigami.Theme.View
                Kirigami.Theme.inherit: false
            }
            ListView {
                id: list
                clip: true
                model: {
                    const q = search.text.toLowerCase(), out = []
                    for (let i = 0; i < picker.entries.length; i++)
                        if (!q || picker.label(picker.entries[i]).toLowerCase().includes(q)) out.push(i)
                    return out
                }
                delegate: QQC2.ItemDelegate {
                    required property int modelData
                    width: list.width
                    text: picker.label(picker.entries[modelData])
                    highlighted: picker.current === modelData
                    icon.name: highlighted ? "checkmark" : ""
                    height: Kirigami.Units.gridUnit * 2.2
                    leftPadding: highlighted ? Kirigami.Units.largeSpacing : Kirigami.Units.largeSpacing * 2 + Kirigami.Units.iconSizes.smallMedium
                    onClicked: picker.current = modelData
                }
                // The list has no size until its page is first shown.
                function reveal() { if (visible && height > 0 && !search.text) positionViewAtIndex(picker.current, ListView.Center) }
                onHeightChanged: Qt.callLater(reveal)
                onVisibleChanged: Qt.callLater(reveal)
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Kirigami.Theme.backgroundColor

        ColumnLayout {
            anchors.centerIn: parent
            // The on-screen keyboard covers the bottom of the window.
            anchors.verticalCenterOffset: 0
            width: Math.min(parent.width - Kirigami.Units.gridUnit * 2, Kirigami.Units.gridUnit * 30)
            height: Math.min(parent.height - Kirigami.Units.gridUnit, Kirigami.Units.gridUnit * 32)
            spacing: Kirigami.Units.largeSpacing

            Kirigami.Heading {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: window.titles[window.step]
                level: 1
            }

            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: window.step

                Picker { id: language; entries: setup.languages; role: "name"; current: setup.language }
                Picker { id: keyboard; entries: setup.layouts; role: "name"; current: setup.layout }
                Picker { id: zone; entries: setup.zones; current: setup.zone }

                QQC2.ScrollView {
                    contentWidth: availableWidth
                    Kirigami.FormLayout {
                        width: parent.width
                        QQC2.TextField {
                            id: full
                            Kirigami.FormData.label: "Name:"
                            property string derived: ""
                            onTextEdited: {
                                const next = setup.userNameFor(text)
                                if (user.text === derived) user.text = next
                                derived = next
                            }
                            onAccepted: user.forceActiveFocus()
                        }
                        QQC2.TextField {
                            id: user
                            Kirigami.FormData.label: "User name:"
                            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhPreferLowercase | Qt.ImhNoPredictiveText
                            onAccepted: password.forceActiveFocus()
                        }
                        Kirigami.PasswordField {
                            id: password
                            Kirigami.FormData.label: "Password:"
                            onAccepted: again.forceActiveFocus()
                        }
                        Kirigami.PasswordField {
                            id: again
                            Kirigami.FormData.label: "Repeat password:"
                            onAccepted: if (window.ready) window.step++
                        }
                        QQC2.Label {
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            color: Kirigami.Theme.negativeTextColor
                            text: user.text && !setup.validUserName(user.text) ? "Use a lowercase name of letters and digits that is not taken."
                                : again.text && again.text !== password.text ? "The passwords are different." : ""
                        }
                        QQC2.Label {
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            opacity: 0.7
                            text: "You need this password for sudo."
                        }
                    }
                }

                ColumnLayout {
                    RowLayout {
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignHCenter
                        spacing: Kirigami.Units.gridUnit
                        Repeater {
                            model: [{name: "Light", dark: false, back: "#eff0f1", bar: "#dee0e2", text: "#232629"},
                                    {name: "Dark", dark: true, back: "#202326", bar: "#292c30", text: "#fcfcfc"}]
                            delegate: ColumnLayout {
                                required property var modelData
                                Layout.fillWidth: true
                                Rectangle {
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: width * 0.62
                                    radius: Kirigami.Units.cornerRadius
                                    color: "#3daee9"
                                    border.width: window.dark === modelData.dark ? 3 : 1
                                    border.color: window.dark === modelData.dark ? Kirigami.Theme.highlightColor : Kirigami.Theme.disabledTextColor
                                    Rectangle {
                                        x: parent.width * 0.15; y: parent.height * 0.15
                                        width: parent.width * 0.6; height: parent.height * 0.5
                                        radius: 3
                                        color: modelData.back
                                        Rectangle { width: parent.width; height: parent.height * 0.2; radius: 3; color: modelData.bar }
                                        Rectangle { x: parent.width * 0.1; y: parent.height * 0.4; width: parent.width * 0.6; height: 3; color: modelData.text }
                                        Rectangle { x: parent.width * 0.1; y: parent.height * 0.6; width: parent.width * 0.4; height: 3; color: modelData.text }
                                    }
                                    Rectangle {
                                        anchors { left: parent.left; right: parent.right; bottom: parent.bottom; margins: 3 }
                                        height: parent.height * 0.12
                                        color: modelData.bar
                                    }
                                    TapHandler { onTapped: window.dark = modelData.dark }
                                }
                                QQC2.RadioButton {
                                    Layout.alignment: Qt.AlignHCenter
                                    text: modelData.name
                                    checked: window.dark === modelData.dark
                                    onClicked: window.dark = modelData.dark
                                }
                            }
                        }
                    }
                    Kirigami.InlineMessage {
                        Layout.fillWidth: true
                        type: Kirigami.MessageType.Error
                        visible: setup.error !== ""
                        text: setup.error
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.Button {
                    text: "Back"
                    icon.name: "go-previous"
                    visible: window.step > 0
                    enabled: !setup.busy
                    onClicked: window.step--
                }
                Item { Layout.fillWidth: true }
                QQC2.BusyIndicator { running: setup.busy; visible: running }
                QQC2.Button {
                    text: window.step === 4 ? "Start using Debian" : "Next"
                    icon.name: window.step === 4 ? "checkmark" : "go-next"
                    enabled: window.ready && !setup.busy
                    highlighted: true
                    onClicked: {
                        if (window.step < 4) window.step++
                        else setup.apply(language.current, keyboard.current, zone.current, full.text, user.text, password.text, window.dark)
                    }
                }
            }
        }
    }
}
