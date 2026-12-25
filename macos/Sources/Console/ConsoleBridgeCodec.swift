import Foundation

/// Wire-format helpers for the in-process console bridge.
///
/// The page talks JSON-shaped objects through `window.chrome.webview`
/// (WebView2 protocol). On macOS the shim forwards the same objects through
/// `WKScriptMessage`, and native pushes them back by evaluating
/// `window.__vjConsoleReceive(<json literal>)` inside the page.
///
/// Everything here is pure Foundation and thread-safe; only the final
/// `evaluateJavaScript` call has to happen on the main thread.
enum ConsoleBridgeCodec {
    /// Name of the WKScriptMessageHandler registered on the console web view.
    /// Must match `HANDLER_NAME` in console_shim.js.
    static let messageHandlerName = "vjConsole"

    /// Entry point installed by console_shim.js at document start.
    static let receiveFunctionName = "__vjConsoleReceive"

    /// Upper bound for a single native -> JS message. `players` snapshots may
    /// carry six base64 cover images, so this is deliberately generous; the
    /// real guard is `JSONSerialization.isValidJSONObject` below.
    static let defaultMaximumOutgoingBytes = 64 * 1024 * 1024

    /// Payloads at or above this size are mentioned through the logger so the
    /// host can spot expensive snapshots (e.g. artwork sent at a high rate).
    static let defaultSlowSendWarningBytes = 4 * 1024 * 1024

    enum EncodingFailure: Error, CustomStringConvertible {
        case notJSONCompatible
        case notUTF8
        case tooLarge(actual: Int, limit: Int)
        case serialization(String)

        var description: String {
            switch self {
            case .notJSONCompatible:
                return "message is not a JSON object (NaN, Infinity, Date, Data or custom objects are not allowed)"
            case .notUTF8:
                return "JSON payload is not valid UTF-8"
            case .tooLarge(let actual, let limit):
                return "message is \(actual) bytes, above the \(limit) byte limit"
            case .serialization(let detail):
                return "JSONSerialization failed: \(detail)"
            }
        }
    }

    /// Serializes a message to UTF-8 JSON. Uses `.withoutEscapingSlashes` so
    /// base64 `data:` URLs do not grow by a third, and because `/` is legal
    /// both in JSON strings and in JavaScript string literals.
    static func jsonData(for message: [String: Any], maximumBytes: Int) throws -> Data {
        guard JSONSerialization.isValidJSONObject(message) else {
            throw EncodingFailure.notJSONCompatible
        }
        let data: Data
        do {
            data = try JSONSerialization.data(withJSONObject: message, options: [.withoutEscapingSlashes])
        } catch {
            throw EncodingFailure.serialization(error.localizedDescription)
        }
        if data.count > maximumBytes {
            throw EncodingFailure.tooLarge(actual: data.count, limit: maximumBytes)
        }
        return data
    }

    /// Builds the JavaScript expression that hands `message` to the page shim:
    ///
    ///     window.__vjConsoleReceive({"type":"init",...});
    ///
    /// The JSON literal is inserted verbatim as a JavaScript expression. That
    /// is safe because JSON is a subset of JavaScript expressions, with one
    /// historical wrinkle: U+2028/U+2029 are valid unescaped in JSON strings
    /// but were line terminators in pre-ES2019 JavaScript, so they are escaped
    /// here. JSONSerialization itself escapes quotes, backslashes and all
    /// control characters (including newlines), which is what protects page
    /// strings such as song titles containing `<`, `</script>`, quotes, etc.
    static func receiveScript(for message: [String: Any], maximumBytes: Int = defaultMaximumOutgoingBytes) throws -> String {
        let data = try jsonData(for: message, maximumBytes: maximumBytes)
        guard var json = String(data: data, encoding: .utf8) else {
            throw EncodingFailure.notUTF8
        }
        if json.contains("\u{2028}") || json.contains("\u{2029}") {
            json = json
                .replacingOccurrences(of: "\u{2028}", with: "\\u2028")
                .replacingOccurrences(of: "\u{2029}", with: "\\u2029")
        }
        return "window.\(receiveFunctionName)(\(json));"
    }

    /// Normalizes `WKScriptMessage.body` to a string-keyed dictionary. WebKit
    /// hands plain JS objects over as `NSDictionary` / `[String: Any]`.
    static func messageObject(from body: Any) -> [String: Any]? {
        if let dictionary = body as? [String: Any] { return dictionary }
        guard let dictionary = body as? NSDictionary else { return nil }
        var result: [String: Any] = [:]
        result.reserveCapacity(dictionary.count)
        for (key, value) in dictionary {
            guard let key = key as? String else { return nil }
            result[key] = value
        }
        return result
    }
}
