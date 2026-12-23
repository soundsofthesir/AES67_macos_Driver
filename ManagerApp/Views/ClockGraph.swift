import Charts
import SwiftUI

/// The device's distance from PTP over the last 10 minutes
struct ClockGraph: View {
    let history: ClockHistory
    let now: Date
    @State private var pointed: Date?
    @ScaledMetric private var height: CGFloat = 104

    var body: some View {
        VStack(spacing: 4) {
            HStack {
                Text("Device clock to PTP, µs")
                Spacer()
                Text(pointedText ?? localized("Last 10 minutes")).monospacedDigit()
            }
            .font(.callout)
            .foregroundColor(.secondary)
            chart
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(localized("Device clock to PTP, µs"))
        .accessibilityValue(spokenValue)
    }

    private var chart: some View {
        Chart(history.points) { point in
            LineMark(x: .value("Time", point.time), y: .value("µs", point.microseconds),
                     series: .value("Line", point.line))
                .foregroundStyle(Color.accentColor)
        }
        .chartXScale(domain: now.addingTimeInterval(-ClockHistory.length)...now)
        .chartYScale(domain: -history.scale...history.scale)
        .chartXAxis(.hidden)
        .chartYAxis {
            AxisMarks(position: .leading, values: [-history.scale, 0, history.scale])
        }
        .chartOverlay { chart in
            GeometryReader { space in
                Color.clear.contentShape(Rectangle()).onContinuousHover { phase in
                    switch phase {
                    case .active(let place):
                        pointed = chart.value(atX: place.x - space[chart.plotAreaFrame].minX)
                    case .ended: pointed = nil
                    }
                }
            }
        }
        .frame(height: height)
    }

    private var pointedText: String? {
        pointed.flatMap { history.point(nearest: $0) }.map { history.text(of: $0, now: now) }
    }

    private var spokenValue: String {
        guard let last = history.points.last else { return "" }
        let largest = history.points.map { abs($0.microseconds) }.max() ?? 0
        return localized("%1$@ now, at most %2$@ in the last 10 minutes", decimalText(last.microseconds),
                         decimalText(largest))
    }
}
