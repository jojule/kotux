// SPDX-License-Identifier: GPL-2.0-only
import ExtensionFoundation
import Foundation

@objc protocol KotuxControl {
    func attach(_ stream: FileHandle, reply: @escaping (Int32) -> Void)
}

private final class Service: NSObject, KotuxControl, @unchecked Sendable {
    private let lock = NSLock()
    private var attached = false

    func attach(_ stream: FileHandle, reply: @escaping (Int32) -> Void) {
        lock.lock()
        defer { lock.unlock() }
        guard !attached else { reply(EALREADY); return }
        let fd = dup(stream.fileDescriptor)
        guard fd >= 0 else { reply(errno); return }
        attached = true
        DispatchQueue.global(qos: .userInitiated).async { machine_serve(fd) }
        reply(0)
    }
}

@main
struct KotuxService: AppExtension {
    private let service = Service()

    var configuration: some AppExtensionConfiguration {
        ConnectionHandler { [service] connection in
            connection.exportedInterface = NSXPCInterface(with: KotuxControl.self)
            connection.exportedObject = service
            connection.resume()
            return true
        }
    }
}
