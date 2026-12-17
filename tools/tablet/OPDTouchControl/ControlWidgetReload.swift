// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
import WidgetKit

@_cdecl("opd_reload_control_center")
public func opd_reload_control_center() {
    if #available(macOS 26.0, *) {
        ControlCenter.shared.reloadAllControls()
    }
}
