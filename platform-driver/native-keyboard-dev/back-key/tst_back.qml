import QtQuick 2.12
import QtTest 1.2
import Lomiri.Components 1.3

MainView {
    id: root
    width: 400
    height: 600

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

    TestCase {
        name: "Back"
        when: windowShown

        function test_esc_goes_back_only_when_there_is_a_page_to_go_back_to() {
            compare(stack.depth, 1)
            keyClick(Qt.Key_Escape)
            wait(100)
            compare(stack.depth, 1)
            stack.push(second)
            compare(stack.depth, 2)
            wait(400)
            keyClick(Qt.Key_Escape)
            wait(400)
            compare(stack.depth, 1)
            keyClick(Qt.Key_Escape)
            wait(100)
            compare(stack.depth, 1)
        }
    }
}
