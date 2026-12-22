import Foundation

private func startupError(_ operation: String) -> HostFailure {
    HostFailure("HOST_NOT_RUNNING", "\(operation): \(String(cString: strerror(errno)))")
}

func closeOnExec(_ fd: Int32, nonblocking: Bool) throws {
    guard fcntl(fd, F_SETFD, FD_CLOEXEC) == 0, fcntl(fd, F_SETFL, nonblocking ? O_NONBLOCK : 0) == 0 else {
        throw startupError("Configuring file descriptor")
    }
}

final class HostSocket {
    private var lockFD: Int32 = -1
    private var listener: Int32 = -1
    private var boundSocketInode: ino_t?
    private var source: DispatchSourceRead?
    private let socketPath: String
    private let directory: String

    init(identity: HostIdentity, takeover: Bool) throws {
        var path = [CChar](repeating: 0, count: Int(SCRY_MAX_PATH))
        let resolution = scry_glass_host_resolve_socket(&path, path.count)
        guard resolution >= 0 else { throw HostFailure("HOST_NOT_RUNNING", "No usable local socket path.") }
        socketPath = cString(path)
        if resolution == 0 {
            guard scry_glass_host_default_dir(&path, path.count) >= 0 else {
                throw HostFailure("HOST_NOT_RUNNING", "No usable host directory.")
            }
            directory = cString(path)
        } else {
            directory = (socketPath as NSString).deletingLastPathComponent
        }
        guard socketPath != directory + "/glass-host.json", socketPath != directory + "/" + SCRY_GLASS_HOST_LOCK_NAME else {
            throw HostFailure("HOST_NOT_RUNNING", "The host socket must not replace its lock or metadata.")
        }
        var error = [CChar](repeating: 0, count: Int(SCRY_MAX_TEXT))
        guard scry_glass_host_resolve_lock(&path, path.count) == 0,
              scry_glass_host_ensure_private_dir(directory, &error, error.count) == 0 else {
            throw HostFailure("HOST_NOT_RUNNING", "Cannot secure host directory. \(cString(error))")
        }

        let lock = open(cString(path), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0o600)
        guard lock >= 0 else { throw startupError("Opening the host lock") }
        var info = stat()
        guard fstat(lock, &info) == 0, info.st_uid == geteuid(), info.st_mode & S_IFMT == S_IFREG,
              info.st_nlink == 1, info.st_mode & 0o077 == 0 else {
            close(lock)
            throw HostFailure("HOST_NOT_RUNNING", "The host lock must be a private, user-owned file.")
        }
        let deadline = scry_glass_engine_now_ns() + (takeover ? 1_500_000_000 : 0)
        while flock(lock, LOCK_EX | LOCK_NB) != 0 {
            let code = errno
            guard code == EWOULDBLOCK, scry_glass_engine_now_ns() < deadline else {
                close(lock)
                if code == EWOULDBLOCK {
                    throw HostFailure("HOST_INSTALLATION_MISMATCH", "Another copy of Scry is hosting Glass. Quit that copy and reopen this one.")
                }
                throw HostFailure("HOST_NOT_RUNNING", "Cannot acquire the host lock: \(String(cString: strerror(code)))")
            }
            usleep(20_000)
        }
        lockFD = lock
        do {
            try bindListener()
            var metadata = identity.metadata
            metadata["socket_path"] = socketPath
            metadata["started_at_unix_s"] = Int(Date().timeIntervalSince1970)
            try writeMetadata(JSONSerialization.data(withJSONObject: metadata, options: [.sortedKeys, .withoutEscapingSlashes]))
        } catch {
            release()
            throw error
        }
    }

    private func bindListener() throws {
        var info = stat()
        if lstat(socketPath, &info) == 0 {
            guard info.st_mode & S_IFMT == S_IFSOCK, info.st_uid == geteuid(), unlink(socketPath) == 0 else {
                throw HostFailure("HOST_NOT_RUNNING", "Refusing to replace an unexpected file at the host socket path.")
            }
        } else if errno != ENOENT { throw startupError("Inspecting the host socket") }
        listener = socket(AF_UNIX, SOCK_STREAM, 0)
        guard listener >= 0 else { throw startupError("Creating the host socket") }
        try closeOnExec(listener, nonblocking: true)
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
        let bytes = Array(socketPath.utf8) + [0]
        guard bytes.count <= MemoryLayout.size(ofValue: address.sun_path) else { throw HostFailure.invalid }
        withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: bytes) }
        let result = withUnsafePointer(to: &address) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(listener, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard result == 0, lstat(socketPath, &info) == 0, info.st_mode & S_IFMT == S_IFSOCK,
              info.st_uid == geteuid() else { throw startupError("Binding the host socket") }
        boundSocketInode = info.st_ino
        guard chmod(socketPath, 0o600) == 0, listen(listener, 32) == 0 else { throw startupError("Listening for clients") }
    }

    private func writeMetadata(_ data: Data) throws {
        let path = directory + "/glass-host.json"
        let temp = path + "." + UUID().uuidString
        let fd = open(temp, O_CREAT | O_WRONLY | O_CLOEXEC | O_EXCL | O_NOFOLLOW, 0o600)
        guard fd >= 0 else { throw startupError("Creating host metadata") }
        defer { close(fd) }
        do {
            try FileHandle(fileDescriptor: fd, closeOnDealloc: false).write(contentsOf: data)
            guard rename(temp, path) == 0 else { throw startupError("Publishing host metadata") }
        } catch {
            unlink(temp)
            throw error
        }
    }

    func serve(_ worker: @escaping @Sendable (Int32) -> Void) {
        let fd = listener
        let slots = DispatchSemaphore(value: 64)
        let reader = DispatchSource.makeReadSource(fileDescriptor: fd, queue: DispatchQueue(label: "io.griset.scry.listener"))
        reader.setEventHandler {
            let client = accept(fd, nil, nil)
            guard client >= 0 else { return }
            var enable: Int32 = 1
            var timeout = timeval(tv_sec: 0, tv_usec: 250_000)
            guard (try? closeOnExec(client, nonblocking: false)) != nil,
                  setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enable, socklen_t(MemoryLayout.size(ofValue: enable))) == 0,
                  setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout.size(ofValue: timeout))) == 0,
                  slots.wait(timeout: .now()) == .success else { close(client); return }
            Thread.detachNewThread {
                defer { close(client); slots.signal() }
                autoreleasepool { worker(client) }
            }
        }
        source = reader
        reader.resume()
    }

    func release() {
        if let source {
            let done = DispatchSemaphore(value: 0)
            source.setCancelHandler { done.signal() }
            source.cancel()
            done.wait()
            self.source = nil
        }
        if listener >= 0 { close(listener); listener = -1 }
        guard lockFD >= 0 else { return }
        var info = stat()
        if let boundSocketInode, lstat(socketPath, &info) == 0, info.st_ino == boundSocketInode,
           info.st_mode & S_IFMT == S_IFSOCK, info.st_uid == geteuid() {
            unlink(socketPath)
        }
        close(lockFD)
        lockFD = -1
    }

    deinit { release() }
}
