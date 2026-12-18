import QtQuick 2.12
import QtTest 1.2
import Lomiri.Components 1.3

MainView {
    id: root
    width: 400
    height: 600

    AdaptivePageLayout {
        id: layout
        anchors.fill: parent
        primaryPage: first
        Page {
            id: first
            header: PageHeader { title: "first" }
        }
        Page {
            id: second
            header: PageHeader { title: "second" }
        }
    }

    TestCase {
        name: "AdaptiveBack"
        when: windowShown

        function test_esc_removes_the_added_page() {
            layout.addPageToCurrentColumn(first, second)
            wait(500)
            compare(second.visible, true)
            keyClick(Qt.Key_Escape)
            wait(500)
            compare(second.visible, false)
            compare(first.visible, true)
        }
    }
}
