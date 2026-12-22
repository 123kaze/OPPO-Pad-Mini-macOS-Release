// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-updater — Standalone CLI & root LaunchDaemon for OPPO Pad Mini (OPD2515) OTA updates.
// Unified `--json` output for OPDTouchControl GUI, SSH terminals, and automated agents.

import Darwin
import Foundation

private func printJSON<T: Encodable>(_ obj: T) {
    let enc = JSONEncoder()
    enc.outputFormatting = [.prettyPrinted, .sortedKeys]
    if let data = try? enc.encode(obj), let s = String(data: data, encoding: .utf8) {
        print(s)
    }
}

private func printNDJSON<T: Encodable>(_ obj: T) {
    let enc = JSONEncoder()
    enc.outputFormatting = [.sortedKeys]
    if let data = try? enc.encode(obj), let s = String(data: data, encoding: .utf8) {
        print(s)
        fflush(stdout)
    }
}

private func usage() {
    let txt = """
    opd-updater v\(OPDUpdaterConstants.updaterVersion) — OPPO Pad Mini (OPD2515) Dual-Slot Native OTA Updater

    Commands:
      status [--json]
      check [--channel stable|prerelease] [--local <path>] [--oss-only] [--json]
      stage-next (--release <tag> | --local <path>) [--channel stable|prerelease] [--oss-only] [--json] [--progress-ndjson]
      commit-pending [--json]
      promote-stable [--json]
      rollback [--json]
      init-builder [--workspace <dir>] [--repo-dir <dir>] [--fw-dir <dir>] [--esp-dir <dir>] [--runtime-dir <dir>] [--skip-clone] [--skip-kernelcache] [--json]
      install-daemon [--app <path>] [--json]
      update-companions --from <dir> [--json]
      daemon [--socket <path>]
    """
    fputs(txt + "\n", stderr)
}

@main
struct OPDUpdaterCLI {
    static func main() {
        let args = Array(CommandLine.arguments.dropFirst())
        guard let cmd = args.first, cmd != "-h", cmd != "--help" else {
            usage()
            exit(args.isEmpty ? 2 : 0)
        }

        let rest = Array(args.dropFirst())
        let wantJSON = rest.contains("--json")
        let wantProgress = rest.contains("--progress-ndjson")

        func flagValue(_ name: String) -> String? {
            guard let idx = rest.firstIndex(of: name), idx + 1 < rest.count else { return nil }
            return rest[idx + 1]
        }

        let channelStr = flagValue("--channel") ?? "stable"
        let channel = OPDOtaChannel(rawValue: channelStr) ?? .stable

        do {
            switch cmd {
            case "daemon":
                let sock = flagValue("--socket") ?? OPDUpdaterConstants.socketPath
                try OPDUpdaterDaemon.runForever(socketPath: sock)

            case "status":
                let st = OPDUpdaterEngine.status(daemonReachable: FileManager.default.fileExists(atPath: OPDUpdaterConstants.socketPath))
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: st))
                } else {
                    print("release=\(st.buildInfo.release) git=\(st.buildInfo.git) boot=\(st.buildInfo.boot) slot=\(st.currentSlot) default=\(st.defaultEntry) esp_found=\(st.buildInfo.espFound ? 1 : 0) can_promote=\(st.canPromoteStable ? 1 : 0)")
                }

            case "check":
                let res = try OPDUpdaterEngine.check(channel: channel, localPath: flagValue("--local"), exactTag: flagValue("--release"), ossOnly: rest.contains("--oss-only"))
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: res))
                } else {
                    print("release=\(res.manifest.release) source=\(res.source) sig=\(res.signatureVerified ? "OK" : "UNVERIFIED") can_install=\(res.canInstall ? 1 : 0) download=\(res.diffPlan.downloadBytes) B reused=\(res.diffPlan.reusedBytes) B blockers=\(res.blockers.count)")
                    for b in res.blockers {
                        print("  BLOCKER [\(b.code.rawValue)] \(b.title): \(b.detail)")
                    }
                }

            case "stage-next":
                let rel = flagValue("--release")
                let loc = flagValue("--local")
                if rel == nil && loc == nil {
                    throw OPDUpdaterSysError.stateInvalid("stage-next requires --release <tag> or --local <path>")
                }
                let st = try OPDUpdaterEngine.stageNext(channel: channel, releaseTag: rel, localPath: loc, ossOnly: rest.contains("--oss-only")) { ev in
                    if wantProgress {
                        printNDJSON(ev)
                    } else if !wantJSON {
                        fputs(String(format: "[%3.0f%%] [%@] %@\n", ev.fraction * 100.0, ev.stage, ev.message), stderr)
                    }
                }
                if wantJSON || wantProgress {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: st))
                } else {
                    print("STAGED next slot successfully (default=\(st.defaultEntry), fallback=\(st.fallbackEntry)). Reboot to boot into canary.")
                }

            case "commit-pending":
                let (action, st) = try OPDUpdaterEngine.commitPending()
                struct CommitOut: Codable { let action: String; let status: OPDUpdaterStatus }
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: CommitOut(action: action, status: st)))
                } else {
                    print("commit-pending: \(action)")
                }

            case "promote-stable":
                let st = try OPDUpdaterEngine.promoteStable()
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: st))
                } else {
                    print("PROMOTED next -> stable successfully (default=\(st.defaultEntry)).")
                }

            case "rollback":
                let st = try OPDUpdaterEngine.rollback()
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: st))
                } else {
                    print("ROLLED BACK default -> macos-stable successfully.")
                }

            case "init-builder":
                let out = try OPDLocalBuilderBridge.initBuilder(
                    workspace: flagValue("--workspace"),
                    repoDir: flagValue("--repo-dir"),
                    fwDir: flagValue("--fw-dir"),
                    espDir: flagValue("--esp-dir"),
                    runtimeDir: flagValue("--runtime-dir"),
                    skipClone: rest.contains("--skip-clone"),
                    skipKernelCache: rest.contains("--skip-kernelcache")
                )
                if wantJSON {
                    print(out)
                } else {
                    print("Builder initialized:\n\(out)")
                }

            case "install-daemon":
                let info = try OPDUpdaterEngine.installDaemon(fromAppBundle: flagValue("--app"))
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: info))
                } else {
                    print("Installed & reloaded opd-updaterd v\(info["version"] ?? "") -> \(info["binary"] ?? "")")
                }

            case "update-companions":
                guard let fromDir = flagValue("--from") else {
                    throw OPDUpdaterSysError.stateInvalid("update-companions requires --from <dir>")
                }
                let dirURL = URL(fileURLWithPath: fromDir)
                let manifestURL = dirURL.appendingPathComponent("manifest.json")
                let sigURL = dirURL.appendingPathComponent("manifest.json.sig")
                let mData = try Data(contentsOf: manifestURL)
                let sData = try Data(contentsOf: sigURL)
                guard OPDOtaCrypto.verifyEd25519(manifestData: mData, signatureData: sData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
                    throw OPDUpdaterSysError.signatureInvalid("manifest.json.sig rejected in \(fromDir)")
                }
                let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: mData)
                let installed = try OPDUpdaterEngine.installCompanions(from: dirURL, companions: manifest.companions)
                var state = OPDSystemProbe.loadState()
                for (k, v) in installed { state.installedCompanionSha256[k] = v }
                try OPDSystemProbe.saveState(state)
                if wantJSON {
                    printJSON(OPDCommandEnvelope(ok: true, command: cmd, data: installed))
                } else {
                    print("Updated \(installed.count) companion(s).")
                }

            default:
                usage()
                exit(2)
            }
        } catch {
            if wantJSON || wantProgress {
                printJSON(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "failed", detail: error.localizedDescription))
            } else {
                fputs("ERROR [\(cmd)]: \(error.localizedDescription)\n", stderr)
            }
            exit(1)
        }
    }
}
