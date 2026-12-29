import Foundation

package typealias ProgressHandler = @convention(c) (UnsafeMutableRawPointer?, Double) -> Bool

private final class ProgressReporter: @unchecked Sendable {
    let report: @Sendable (Double) -> Void
    let checkpoint: @Sendable () -> Void
    let lock = NSLock()
    var cancelled = false
    var reported = -1.0
    var nextReport = DispatchTime.now()
    var stopped = false

    init(_ report: @escaping @Sendable (Double) -> Void, checkpoint: @escaping @Sendable () -> Void) {
        self.report = report
        self.checkpoint = checkpoint
    }
}

/// Runs `body` with a handler that reports its progress and stops it once the task is cancelled. `body` returns
/// whether it succeeded and otherwise leaves a message. Each call of the handler calls `checkpoint`, which may block.
package func withProgress(
    _ progress: @escaping @Sendable (Double) -> Void,
    checkpoint: @escaping @Sendable () -> Void = {},
    _ body: @escaping @Sendable (
        UnsafeMutableRawPointer?,
        ProgressHandler?,
        UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>
    ) -> Bool
) async throws {
    let reporter = ProgressReporter(progress, checkpoint: checkpoint)
    try await withTaskCancellationHandler {
        try await blocking {
            var message: UnsafeMutablePointer<CChar>?
            let succeeded = withExtendedLifetime(reporter) {
                body(Unmanaged.passUnretained(reporter).toOpaque(), { context, fraction in
                    let reporter = Unmanaged<ProgressReporter>.fromOpaque(context!).takeUnretainedValue()
                    reporter.checkpoint()
                    if fraction < 1, reporter.lock.withLock({ reporter.cancelled }) {
                        reporter.stopped = true
                        return false
                    }
                    if fraction != reporter.reported {
                        let now = DispatchTime.now()
                        if reporter.reported < 0 || fraction >= 1 || now >= reporter.nextReport {
                            reporter.reported = fraction
                            reporter.nextReport = now + .milliseconds(100)
                            reporter.report(fraction)
                        }
                    }
                    return true
                }, &message)
            }
            guard succeeded else {
                let error = MessageError(consuming: message)
                if reporter.stopped {
                    throw CancellationError()
                }
                throw error
            }
        }
    } onCancel: {
        reporter.lock.withLock { reporter.cancelled = true }
    }
}
