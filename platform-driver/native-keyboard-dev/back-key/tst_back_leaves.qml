import QtQuick 2.12
import QtQuick.Window 2.2
import QtTest 1.2
import Lomiri.Components 1.3
import Lomiri.Components.Popups 1.3

// Back (Esc) that nothing in the app took: an open dialog closes first, then the app leaves. The window's
// closing signal counts each leave and refuses it, so the test window stays.
MainView {
    id: root
    width: 400
    height: 600

    property int leaves: 0

    PageStack {
        id: stack
        Component.onCompleted: push(first)
        Page {
            id: first
            visible: false
            header: PageHeader { title: "first" }
        }
        Page {
            id: second
            visible: false
            header: PageHeader { title: "second" }
        }
    }

    // A bare PopupBase: what Dialog and Popover are made of, without their drawing, which the software
    // renderer used for this test cannot do.
    Component {
        id: dialogComponent
        PopupBase {
            Rectangle {
                width: 200
                height: 100
                color: "grey"
            }
        }
    }

    Connections {
        target: root.Window.window
        onClosing: {
            root.leaves++;
            close.accepted = false;
        }
    }

    TestCase {
        name: "BackLeaves"
        when: windowShown

        function init() {
            while (stack.depth > 1)
                stack.pop();
            root.leaves = 0;
            wait(200);
        }

        function test_a_page_to_go_back_to_comes_first() {
            stack.push(second);
            wait(400);
            keyClick(Qt.Key_Escape);
            wait(400);
            compare(stack.depth, 1);
            compare(root.leaves, 0);
        }

        function test_an_open_dialog_closes_before_the_app_leaves() {
            PopupUtils.open(dialogComponent);
            wait(400);
            keyClick(Qt.Key_Escape);
            wait(400);
            compare(root.leaves, 0);
            keyClick(Qt.Key_Escape);
            wait(200);
            compare(root.leaves, 1);
        }

        function test_with_nothing_to_go_back_to_the_app_leaves() {
            keyClick(Qt.Key_Escape);
            wait(200);
            compare(root.leaves, 1);
        }
    }
}
