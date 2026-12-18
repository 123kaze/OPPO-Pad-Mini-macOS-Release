// SPDX-License-Identifier: BSD-2-Clause-Patent
import Cocoa
import InputMethodKit

let kConnectionName = "OPDRime_Connection"
let identifier = Bundle.main.bundleIdentifier ?? "org.unixnu.inputmethod.OPDRime"
let server = IMKServer(name: kConnectionName, bundleIdentifier: identifier)

let app = NSApplication.shared
app.setActivationPolicy(.prohibited)

MainActor.assumeIsolated {
    if let srv = server {
        OPDRimeRuntime.shared.candidatesPanel = IMKCandidates(
            server: srv,
            panelType: kIMKSingleRowSteppingCandidatePanel,
            styleType: kIMKMain
        )
    }
}

app.run()
