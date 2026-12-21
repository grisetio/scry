import Darwin
import Foundation

struct PollRow: Decodable {
    let id: String
    let label: String
    let tooltip: String

    static func rows(at tick: Int) -> [PollRow] {
        (0..<3).map {
            PollRow(id: "cal.poll.row.\($0)", label: "Row \($0): tick \(tick)", tooltip: "Row \($0) telemetry")
        }
    }
}

enum WorldReply {
    case state(seq: Int, value: String)
    case poll(tick: Int, rows: [PollRow])
}

enum WorldRequest {
    enum Kind: String {
        case slow, fast
        var delayMS: Int { self == .slow ? 180 : 30 }
    }

    case state(seq: Int, kind: Kind)
    case poll(tick: Int)

    var localReply: WorldReply {
        switch self {
        case let .state(seq, kind): return .state(seq: seq, value: "\(kind.rawValue)-\(seq)")
        case let .poll(tick): return .poll(tick: tick, rows: PollRow.rows(at: tick))
        }
    }

    func line(id: Int) throws -> Data {
        let method: String
        let params: [String: Any]
        switch self {
        case let .state(seq, kind):
            method = "state.apply"
            params = ["seq": seq, "value": "\(kind.rawValue)-\(seq)", "kind": kind.rawValue]
        case let .poll(tick):
            method = "poll.tick"
            params = ["tick": tick]
        }
        let object: [String: Any] = ["id": id, "method": method, "params": params]
        var line = try JSONSerialization.data(withJSONObject: object)
        line.append(10)
        return line
    }
}

private struct Response: Decodable {
    struct Payload: Decodable {
        let seq: Int?
        let value: String?
        let status: String?
        let tick: Int?
        let rows: [PollRow]?
    }

    let id: Int
    let ok: Bool?
    let result: Payload?

    func validated(for request: WorldRequest) throws -> WorldReply {
        guard ok != false, let result, result.status == nil || result.status == "ok" else {
            throw Failure("world request \(id) failed or omitted result")
        }
        switch request {
        case let .state(seq, _):
            guard result.seq == seq, let value = result.value else {
                throw Failure("invalid state.apply result for id \(id)")
            }
            return .state(seq: seq, value: value)
        case let .poll(tick):
            let expected = PollRow.rows(at: tick)
            guard result.tick == tick, let rows = result.rows, rows.count == expected.count,
                  zip(rows, expected).allSatisfy({ $0.id == $1.id && $0.tooltip == $1.tooltip && !$0.label.isEmpty }) else {
                throw Failure("expected poll.tick \(tick) and three identified telemetry rows for id \(id)")
            }
            return .poll(tick: tick, rows: rows)
        }
    }
}

struct WorldSocket {
    let path: String

    private func systemError(_ operation: String, _ code: Int32 = errno) -> Failure {
        Failure("world socket \(operation): \(String(cString: strerror(code)))")
    }

    func exchange(_ requests: [(id: Int, request: WorldRequest)], timeoutSeconds: Int = 2) throws -> [WorldReply] {
        let deadline = DispatchTime.now() + .seconds(timeoutSeconds)
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { throw systemError("socket") }
        defer { close(fd) }

        func wait(_ events: Int32) throws {
            var descriptor = pollfd(fd: fd, events: Int16(events), revents: 0)
            while true {
                let now = DispatchTime.now()
                guard now < deadline else { throw Failure("world socket timed out after \(timeoutSeconds) seconds") }
                let remaining = (deadline.uptimeNanoseconds - now.uptimeNanoseconds + 999_999) / 1_000_000
                let count = Darwin.poll(&descriptor, 1, Int32(remaining))
                if count > 0 { return }
                if count < 0 && errno != EINTR { throw systemError("poll") }
            }
        }

        var one: Int32 = 1
        var intSize = socklen_t(MemoryLayout<Int32>.size)
        guard fcntl(fd, F_SETFL, O_NONBLOCK) == 0,
              setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, intSize) == 0 else {
            throw systemError("configure")
        }
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
        let bytes = path.utf8
        guard !bytes.isEmpty, bytes.count < MemoryLayout.size(ofValue: address.sun_path) else {
            throw Failure("invalid world socket path")
        }
        withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: bytes) }
        let length = socklen_t(address.sun_len)
        let status = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(fd, $0, length) }
        }
        if status != 0 {
            guard errno == EINPROGRESS || errno == EINTR else { throw systemError("connect") }
            try wait(POLLOUT)
            var error: Int32 = 0
            guard getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &intSize) == 0 else {
                throw systemError("connect status")
            }
            if error != 0 { throw systemError("connect", error) }
        }

        var pending = [Int: WorldRequest]()
        var output = Data()
        for (id, request) in requests {
            pending[id] = request
            output.append(try request.line(id: id))
        }
        try output.withUnsafeBytes { bytes in
            var offset = 0
            while offset < bytes.count {
                try wait(POLLOUT)
                let n = send(fd, bytes.baseAddress!.advanced(by: offset), bytes.count - offset, 0)
                if n < 0 && (errno == EAGAIN || errno == EINTR) { continue }
                guard n > 0 else { throw systemError("send") }
                offset += n
            }
        }

        var buffer = [UInt8](repeating: 0, count: 4096)
        var input = Data()
        var replies = [WorldReply]()
        let decoder = JSONDecoder()
        while !pending.isEmpty {
            try wait(POLLIN)
            let n = recv(fd, &buffer, buffer.count, 0)
            if n < 0 && (errno == EAGAIN || errno == EINTR) { continue }
            guard n >= 0 else { throw systemError("receive") }
            guard n > 0 else { throw Failure("world socket closed with pending ids \(pending.keys.sorted())") }
            input.append(contentsOf: buffer.prefix(n))
            while let end = input.firstIndex(of: 10) {
                guard end - input.startIndex <= 65536 else { throw Failure("world reply exceeds 64 KiB") }
                let response = try decoder.decode(Response.self, from: input[..<end])
                input.removeSubrange(...end)
                guard let request = pending.removeValue(forKey: response.id) else {
                    throw Failure("unexpected world reply id \(response.id)")
                }
                replies.append(try response.validated(for: request))
            }
            guard input.count <= 65536 else { throw Failure("world reply exceeds 64 KiB") }
        }
        return replies
    }
}
