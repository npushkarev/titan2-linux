// SPDX-License-Identifier: GPL-2.0-only
// Lomiri's base file on the Titan 2, loaded with lomiri --qmlfile.
//
// On a nested Mir the screen scale is the host's wl_output scale. That has to stay 1, because qtmir
// matches a display buffer to a screen by geometry and crashes on any other scale. UCUnits replaces
// GRID_UNIT_PX with 8 * scale, so set the grid unit here, before the shell exists.
import QtQml 2.2
import Lomiri.Components 1.3

QtObject {
    id: root

    property var shellComponent: null
    property var shell: null

    // internalGu is Lomiri's own copy of GRID_UNIT_PX. A screen added later resets units to 8 * scale.
    function keepGridUnit() {
        if (units.gridUnit !== internalGu)
            units.gridUnit = internalGu;
    }

    Component.onCompleted: {
        keepGridUnit();
        units.gridUnitChanged.connect(keepGridUnit);
        console.warn("titan2: grid unit", units.gridUnit);

        shellComponent = Qt.createComponent("file:///usr/share/lomiri/ShellApplication.qml");
        if (shellComponent.status !== Component.Ready) {
            console.error("titan2: shell did not load:", shellComponent.errorString());
            return;
        }
        shell = shellComponent.createObject(root);
        if (!shell)
            console.error("titan2: shell was not created:", shellComponent.errorString());
    }
}
