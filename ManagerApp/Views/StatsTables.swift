import SwiftUI

/// A column of figures
private struct Column<Row>: Identifiable {
    let title: String
    var help = ""
    var width: CGFloat = 72
    let figure: KeyPath<Row, Figure>

    var id: String { title }
}

struct ReceiveTable: View {
    let rows: [ReceiveStats]
    @State private var open: Set<String> = []

    private var columns: [Column<ReceiveStats>] {
        [
            Column(title: localized("Packets/s"), figure: \.packets),
            Column(title: localized("Margin, ms"),
                   help: localized("How long before its playout time the latest packet of the last second arrived"),
                   width: 76, figure: \.margin),
            Column(title: localized("Lost"), figure: \.lost),
            Column(title: localized("Late"), help: localized("Arrived after their playout time"), figure: \.late),
            Column(title: localized("Missed"),
                   help: localized("Arrived in time, but written after Core Audio had read past them"),
                   figure: \.missed),
            Column(title: localized("Refused"), help: localized("Wrong format or damaged"), width: 128,
                   figure: \.refused)
        ]
    }

    var body: some View {
        LazyVStack(alignment: .leading, spacing: 0) {
            StatsHeading(text: localized("Receive")).padding(.bottom, 8)
            TableHeader(columns: columns)
            ForEach(rows) { row in
                Divider()
                Button { toggle(row.id) } label: {
                    TableRow(name: row.name, row: row, columns: columns, isOpen: open.contains(row.id))
                }
                .buttonStyle(.plain)
                .accessibilityLabel(row.name)
                .accessibilityValue(spokenFigures(row, columns))
                .accessibilityHint(open.contains(row.id) ? localized("Closes the details") : localized("Opens the details"))
                if open.contains(row.id) && !row.details.isEmpty {
                    Divider()
                    DetailFigures(figures: row.details)
                }
            }
        }
    }

    private func toggle(_ id: String) {
        if open.remove(id) == nil { open.insert(id) }
    }
}

struct SendTable: View {
    let rows: [SendStats]

    private var columns: [Column<SendStats>] {
        let since = Column<SendStats>(title: localized("Since"), width: 112, figure: \.since)
        return [
            Column(title: localized("Packets/s"), figure: \.packets),
            Column(title: localized("Mbit/s"), figure: \.bitRate),
            Column(title: localized("Sent"), width: 116, figure: \.sent),
            Column(title: localized("Skipped"), help: localized("Fell too far behind and were not sent"), width: 96,
                   figure: \.skipped),
            Column(title: localized("Errors"), width: 96, figure: \.errors)
        ] + (rows.contains { $0.since != .empty } ? [since] : [])
    }

    var body: some View {
        LazyVStack(alignment: .leading, spacing: 0) {
            StatsHeading(text: localized("Send")).padding(.bottom, 8)
            TableHeader(columns: columns)
            ForEach(rows) { row in
                Divider()
                TableRow(name: row.name, row: row, columns: columns)
                    .accessibilityElement(children: .ignore)
                    .accessibilityLabel(row.name)
                    .accessibilityValue(spokenFigures(row, columns))
            }
        }
    }
}

private func spokenFigures<Row>(_ row: Row, _ columns: [Column<Row>]) -> String {
    columns.filter { !row[keyPath: $0.figure].text.isEmpty }
        .map { "\($0.title) \(row[keyPath: $0.figure].text)" }
        .joined(separator: ", ")
}

private struct TableHeader<Row>: View {
    let columns: [Column<Row>]
    @ScaledMetric private var scale: CGFloat = 1

    var body: some View {
        HStack(spacing: 0) {
            Text("Stream").frame(maxWidth: .infinity, alignment: .leading)
            ForEach(columns) { column in
                Text(column.title)
                    .frame(width: column.width * scale, alignment: .trailing)
                    .help(column.help)
            }
        }
        .font(.callout)
        .foregroundColor(.secondary)
        .lineLimit(1)
        .padding(.vertical, 4)
        .accessibilityHidden(true)  // each row names its figures
    }
}

private struct TableRow<Row>: View {
    let name: String
    let row: Row
    let columns: [Column<Row>]
    /// Nil for a row that doesn't open
    var isOpen: Bool?
    @ScaledMetric private var scale: CGFloat = 1

    var body: some View {
        HStack(spacing: 0) {
            HStack(spacing: 6) {
                if let isOpen {
                    Image(systemName: "chevron.right")
                        .font(.caption.weight(.semibold))
                        .rotationEffect(.degrees(isOpen ? 90 : 0))
                        .frame(width: 10 * scale)
                }
                Text(name).truncationMode(.middle).help(name)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            ForEach(columns) { column in
                FigureText(figure: row[keyPath: column.figure])
                    .minimumScaleFactor(0.7)
                    .frame(width: column.width * scale, alignment: .trailing)
            }
        }
        .monospacedDigit()
        .lineLimit(1)
        .padding(.vertical, 6)
        .contentShape(Rectangle())
    }
}

private struct DetailFigures: View {
    let figures: [NamedFigure]
    private static let perLine = 3

    var body: some View {
        Grid(alignment: .leadingFirstTextBaseline, horizontalSpacing: 16, verticalSpacing: 4) {
            ForEach(Array(stride(from: 0, to: figures.count, by: Self.perLine)), id: \.self) { start in
                GridRow {
                    ForEach(figures[start..<min(start + Self.perLine, figures.count)]) { item in
                        Text(item.name).foregroundColor(.secondary).accessibilityHidden(true)
                        FigureText(figure: item.figure)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .accessibilityLabel(item.name)
                            .accessibilityValue(item.figure.text)
                    }
                }
            }
        }
        .monospacedDigit()
        .padding(.vertical, 6)
        .padding(.leading, 16)
    }
}

struct FaultTable: View {
    let records: [FaultRecord]
    @ScaledMetric private var timeWidth: CGFloat = 72

    var body: some View {
        LazyVStack(alignment: .leading, spacing: 0) {
            StatsHeading(text: localized("Faults")).padding(.bottom, 8)
            ForEach(records) { record in
                Divider()
                HStack(spacing: 0) {
                    Text(record.start.map(timeText) ?? "").frame(width: timeWidth, alignment: .leading)
                    Text(record.name).frame(maxWidth: .infinity, alignment: .leading).help(record.name)
                    Group {
                        if record.isOver { Text(record.text) } else { FaultText(text: record.text) }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }
                .monospacedDigit()
                .lineLimit(1)
                .padding(.vertical, 6)
                .accessibilityElement(children: .combine)
            }
        }
    }
}
