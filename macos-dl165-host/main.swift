import Cocoa
import Foundation

private func printUsage() {
    let text = """
    DL165Display — Open-source userspace DisplayLink DL-1x5 host for macOS

    Usage:
      DL165Display [options]

    Options:
      --vid <hex|dec>   USB Vendor ID filter (default: 0x17e9)
      --pid <hex|dec>   USB Product ID filter (default: 0 = any)
      --fps <1..60>     Capture frame rate limit (default: 30)
      --verbose         Print detailed USB/capture/throughput logs to stderr
      --cli             Run without menu-bar icon (headless Terminal mode)
      --help            Show this help message and exit
    """
    print(text)
}

private func parseUInt16Arg(_ str: String) -> UInt16? {
    if str.lowercased().hasPrefix("0x") {
        return UInt16(str.dropFirst(2), radix: 16)
    }
    return UInt16(str, radix: 10)
}

private func parseConfig(from args: [String]) -> AppConfig {
    var cfg = AppConfig()
    var i = 1
    while i < args.count {
        let arg = args[i]
        switch arg {
        case "--vid":
            guard i + 1 < args.count, let v = parseUInt16Arg(args[i + 1]) else {
                fputs("Invalid value for --vid\n", stderr)
                exit(2)
            }
            cfg.vidFilter = v
            i += 2
        case "--pid":
            guard i + 1 < args.count, let v = parseUInt16Arg(args[i + 1]) else {
                fputs("Invalid value for --pid\n", stderr)
                exit(2)
            }
            cfg.pidFilter = v
            i += 2
        case "--fps":
            guard i + 1 < args.count, let v = Int(args[i + 1]), (1...60).contains(v) else {
                fputs("Invalid value for --fps (expected 1..60)\n", stderr)
                exit(2)
            }
            cfg.fps = v
            i += 2
        case "--verbose":
            cfg.verbose = true
            i += 1
        case "--cli":
            cfg.cliOnly = true
            i += 1
        case "--help", "-h":
            printUsage()
            exit(0)
        default:
            fputs("Unknown argument: \(arg)\n", stderr)
            printUsage()
            exit(2)
        }
    }
    return cfg
}

let config = parseConfig(from: CommandLine.arguments)

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let delegate = AppDelegate(config: config)
app.delegate = delegate

signal(SIGINT, SIG_IGN)
signal(SIGTERM, SIG_IGN)

let sigintSource = DispatchSource.makeSignalSource(signal: SIGINT, queue: .main)
sigintSource.setEventHandler {
    delegate.shutdown()
    exit(0)
}
sigintSource.resume()

let sigtermSource = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
sigtermSource.setEventHandler {
    delegate.shutdown()
    exit(0)
}
sigtermSource.resume()

app.run()
