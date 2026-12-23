import Foundation

/// Channels in a row on the device's input or output side. The app counts them
/// from 1, the driver's messages from 0.
struct DeviceChannels: Equatable {
    /// How many the device has on each side
    static let limit = 128

    let first: Int
    let count: Int

    var last: Int { first + count - 1 }

    /// Nil if the device doesn't have them all: a hand edit can have any number
    init?(first: Int, count: Int) {
        guard (1...Self.limit).contains(first), count >= 1, count <= Self.limit - first + 1 else { return nil }
        self.first = first
        self.count = count
    }

    /// "9", or "9-10"
    var text: String {
        count > 1 ? localized("%1$@-%2$@", "\(first)", "\(last)") : "\(first)"
    }

    /// `text` for VoiceOver
    var spokenText: String {
        count > 1 ? localized("%1$@ to %2$@", "\(first)", "\(last)") : "\(first)"
    }

    /// "Inputs 9-10", or "Output 3"
    func text(_ direction: StreamDirection) -> String { titled(text, direction) }
    func spokenText(_ direction: StreamDirection) -> String { titled(spokenText, direction) }

    private func titled(_ range: String, _ direction: StreamDirection) -> String {
        switch direction {
        case .receive: return count > 1 ? localized("Inputs %@", range) : localized("Input %@", range)
        case .send: return count > 1 ? localized("Outputs %@", range) : localized("Output %@", range)
        }
    }
}

/// A row of the Channels view: a stream, or free channels between streams
struct ChannelBlock: Identifiable, Equatable {
    let channels: DeviceChannels
    /// Nil for free channels
    let streamID: String?
    let name: String?

    var id: String { streamID ?? "free \(channels.first)" }
}

/// All channels of one side, in order. Streams that share channels each have a row.
func channelBlocks(_ streams: [StreamReading], direction: StreamDirection) -> [ChannelBlock] {
    var blocks: [ChannelBlock] = []
    var next = 1
    func addFree(before end: Int) {
        guard let free = DeviceChannels(first: next, count: end - next) else { return }
        blocks.append(ChannelBlock(channels: free, streamID: nil, name: nil))
    }
    let used = streams.filter { $0.entry.direction == direction }.compactMap { stream in
        stream.channels.map { (stream: stream, channels: $0) }
    }
    for (stream, channels) in inChannelOrder(used, channels: { $0.channels }) {
        addFree(before: channels.first)
        blocks.append(ChannelBlock(channels: channels, streamID: stream.id, name: stream.name))
        next = max(next, channels.last + 1)
    }
    addFree(before: DeviceChannels.limit + 1)
    return blocks
}

/// By first channel. The rest keep their order and come last.
func inChannelOrder<Item>(_ items: [Item], channels: (Item) -> DeviceChannels?) -> [Item] {
    items.enumerated().sorted { item, other in
        let first = channels(item.element)?.first ?? .max
        let second = channels(other.element)?.first ?? .max
        return first == second ? item.offset < other.offset : first < second
    }.map(\.element)
}
