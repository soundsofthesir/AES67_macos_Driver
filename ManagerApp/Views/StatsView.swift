import SwiftUI

struct StatsView: View {
    @ObservedObject var model: ManagerModel
    let data: DriverData

    @ScaledMetric private var smallestWidth: CGFloat = 620
    private static let margin: CGFloat = 24

    /// Scroll bars that always show, as with a mouse, take room from the content
    private var scrollBarWidth: CGFloat {
        NSScroller.preferredScrollerStyle == .legacy
            ? NSScroller.scrollerWidth(for: .regular, scrollerStyle: .legacy) : 0
    }

    var body: some View {
        let groups = model.groups
        GeometryReader { space in
            ScrollView([.horizontal, .vertical]) {
                LazyVStack(alignment: .leading, spacing: 32) {
                    if let status = data.status {
                        ClockStats(data: data, status: status, history: model.clock, report: { model.report })
                    }
                    if !groups.receive.isEmpty { ReceiveTable(rows: groups.receive.map(ReceiveStats.init)) }
                    if !groups.send.isEmpty { SendTable(rows: groups.send.map(SendStats.init)) }
                    if !model.faults.records.isEmpty { FaultTable(records: model.faults.records) }
                }
                .padding(.horizontal, Self.margin)
                .padding(.vertical, 16)
                .frame(width: max(space.size.width - scrollBarWidth, smallestWidth))
                .frame(minHeight: space.size.height - scrollBarWidth, alignment: .top)
            }
        }
    }
}

private struct ClockStats: View {
    let data: DriverData
    let status: DriverMessage.Status
    let history: ClockHistory
    let report: () -> String

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                StatsHeading(text: localized("Clock"))
                Spacer()
                CopyButton(title: localized("Copy report"), text: report)
            }
            HStack(alignment: .top, spacing: 32) {
                FactList(facts: clockFacts(data))
                if data.clockState?.showsOffset == true && history.points.count > 1 {
                    ClockGraph(history: history, now: Date(timeIntervalSince1970: Double(status.madeAtMs) / 1000))
                }
            }
        }
    }
}

struct StatsHeading: View {
    let text: String

    var body: some View {
        Text(text).font(.headline).accessibilityAddTraits(.isHeader)
    }
}
