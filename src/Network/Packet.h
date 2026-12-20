#pragma once
#include <cstdint>
#include <cstring>

#define IM_PACKET_VERSION 0x95
#define IM_PACKET_VERSION_ASM 95h

constexpr int MAX_DATA_SIZE = 1200;

enum PacketType : uint16_t
{
	PacketType_IMID_Announce,
	PacketType_IMID_Acknowledge,
	PacketType_PaletteInfo,
	PacketType_PaletteData,
	PacketType_GameMode,
	PacketType_UploadReplayEnabled_Broadcast,
	PacketType_UploadReplayEnabled_Check,
	PacketType_UploadReplayEnabled_Response,
	PacketType_PaletteDownloadPermission,
	PacketType_PlatinumVoiceChoice,
	// 8.9.2+: PerformanceMonitor::Report, player to player only, at most 1 Hz and only while
	// one of the two has the online window's performance section open. Only ever sent to a
	// peer whose ModVersionInfo advertised kModCap_PerformanceReport, so an older build never
	// receives it.
	PacketType_PerformanceReport,
	// 8.9.2+: PerformanceMonitor ping location (see PerformanceMonitor.h "ROUTE CHECK"). Sent
	// ONLY to the opponent, ONLY while the game's P2P session with them is direct (not relayed),
	// once per match and on change, and only while one of the two has the stats window open.
	PacketType_PingLocation,
	// END OF THE NUMBERED TYPES. 0..11 above are what 8.9.x sends; they keep their numbers
	// forever, and NOTHING new is ever appended here: forks of this mod append their own types
	// at 12, 13... (LungsterX's Dash fork put PacketType_DashMacroSettings at 12, the number an
	// unreleased 9.0 had given its Rebellion III flag, and flipped 9.0 players' song). Every
	// message added from 9.0 on is a tagged message (PacketType_Tagged, below).

	// 9.0+: every mod message added from 9.0 on. One number far from the sequential range, then
	// a TaggedHead in the data naming the message by a four-character tag; see "TAGGED MESSAGES".
	PacketType_Tagged = 0xB90C,
};

// 8.9.2+: rides as the DATA of PacketType_IMID_Acknowledge, which used to be empty. Every
// older build's AcceptAcknowledge/SendAcknowledge ignores packet data, so they still parse the
// packet exactly as before. The announce itself stays empty: it is the one packet a vanilla
// client receives (see RoomManager::SendAnnounce), and it must not change shape.
//
// Exchange: B answers A's announce with an ack carrying B's info and kModInfo_ReplyWanted;
// A (if new) answers that with an ack carrying A's info and no ReplyWanted, so it stops there.
// An old A ignores the data and never replies, which is how B tells "older than 8.9.2".
constexpr uint32_t kModInfoMagic = 0x49564D49; // "IMVI"
constexpr uint8_t kModInfo_ReplyWanted = 1 << 0;
constexpr uint16_t kModCap_PerformanceReport = 1 << 0;
// Sets PerformanceMonitor's Flag_WantsRoute while its stats window is open, so Flag_WantsReports
// alone (the on-screen connection icons) does not start the ping-location exchange. A peer
// without this bit sets Flag_WantsReports only from the window, and is read that way.
constexpr uint16_t kModCap_RouteRequestFlag = 1 << 1;
// Bits 2 and 3 were the burst desync fix and the Rebellion III flag in 9.0 test builds; both
// moved to the feature list below. Do not use them again, and add NO new bits to this field:
// a fork based on 8.9.x owns the free bits as much as we do (see "WHY TAGS").
constexpr uint16_t kModCap_LegacyMask = kModCap_PerformanceReport | kModCap_RouteRequestFlag;

#pragma pack(push, 1)
struct ModVersionInfo
{
	uint32_t magic;       // kModInfoMagic
	uint8_t infoVersion;  // 1
	uint8_t flags;        // kModInfo_*
	uint16_t caps;        // kModCap_*
	char version[24];     // MOD_VERSION, NUL-terminated
};
#pragma pack(pop)
static_assert(sizeof(ModVersionInfo) == 32, "ModVersionInfo is a wire format");

// ---- WHY TAGS (9.0, 2026-12-20) ----------------------------------------------------------------
// Every message of this mod and of every fork of it carries the same IM_PACKET_VERSION (0x95) and
// the same sequential PacketType numbering, so a fork that appends a type and a build of ours that
// appends a type land on the same number, each side reads the other's bytes as its own message,
// and nothing on the wire can tell them apart. The same holds for the kModCap bits: a fork adds
// the next free bit for its feature exactly as we would. That is how a Dash-fork player's Dash
// Macro settings turned a 9.0 player's song into Rebellion III.
//
// So from 9.0 on nothing new is a number anyone else would also pick next:
//   1. One packet type, PacketType_Tagged (0xB90C), outside the sequential range a fork walks.
//   2. Its data starts with a TaggedHead: kTaggedMagic ("OCIM") and the message's own tag, four
//      characters chosen for that message ("R3SV" = Rebellion III song variant). A fork adding a
//      message must pick a tag of its own; colliding needs it to pick the same four characters.
//   3. Each tag has one exact payload size; any other size is not that message.
//   4. A tagged message is read only from a player whose acknowledge listed the matching feature
//      tag (ModFeatureList, below). An 8.9.x-based fork sends no list, so whatever it sends is
//      never read as a 9.0 message even if it got 1-3 right by chance.
// And the 8.9.x types (0..11), whose numbers we cannot move, are each held to their exact size,
// their value range and the room member they must come from (NetworkManager::RecvPacket).
//
// Adding a message: a new tag in TaggedTag, its exact size in TaggedPayloadSize, a feature tag
// for it if older 9.x builds must not be sent it. Never a new PacketType, never a kModCap bit.

constexpr uint32_t FourCC(const char (&s)[5])
{
	return (uint32_t)(uint8_t)s[0] | ((uint32_t)(uint8_t)s[1] << 8) | ((uint32_t)(uint8_t)s[2] << 16) | ((uint32_t)(uint8_t)s[3] << 24);
}

// ---- Feature list: what this build understands ----------------------------------------------------
// Rides in the acknowledge right after the ModVersionInfo. 8.9.2/8.9.3 read the first 32 bytes
// only (dataSize >= sizeof(ModVersionInfo)) and older builds ignore ack data, so they parse the
// ack exactly as before. Tags this build does not know are skipped.
constexpr uint32_t kFeatureListMagic = FourCC("OCFL");
constexpr int kMaxFeatureTags = 32;
#pragma pack(push, 1)
struct ModFeatureListHead
{
	uint32_t magic;   // kFeatureListMagic
	uint8_t count;    // tags that follow (uint32 each), 0..kMaxFeatureTags
	uint8_t reserved[3];
};
#pragma pack(pop)
static_assert(sizeof(ModFeatureListHead) == 8, "wire format");

// The feature tags, and the bit each one sets in IMPlayer::features (a local mask only; the bits
// never go on the wire, so their numbering is ours alone).
enum ModFeature : uint32_t
{
	ModFeature_SongVariant = 1u << 0,      // "R3SV": reads TaggedTag_SongVariant
	ModFeature_BurstDesyncFix = 1u << 1,   // "BDSF": DesyncChecksumFix on (both players need it)
};
struct ModFeatureTag { uint32_t tag; uint32_t bit; };
constexpr ModFeatureTag kModFeatureTags[] = {
	{ FourCC("R3SV"), ModFeature_SongVariant },
	{ FourCC("BDSF"), ModFeature_BurstDesyncFix },
};

// The feature bits in a feature list (data = the ack's data AFTER the ModVersionInfo). 0 for a
// missing or malformed list.
inline uint32_t ParseModFeatureList(const unsigned char* data, uint32_t size)
{
	ModFeatureListHead head;
	if (!data || size < sizeof(head))
		return 0;
	memcpy(&head, data, sizeof(head));
	// At least the listed tags; bytes after them are ignored, so a later build can append more
	// to the acknowledge without 9.0 reading every feature as off.
	if (head.magic != kFeatureListMagic || head.count > kMaxFeatureTags ||
		size < sizeof(head) + head.count * sizeof(uint32_t))
		return 0;
	uint32_t bits = 0;
	for (int i = 0; i < head.count; i++)
	{
		uint32_t tag;
		memcpy(&tag, data + sizeof(head) + i * sizeof(uint32_t), sizeof(tag));
		for (const ModFeatureTag& known : kModFeatureTags)
			if (known.tag == tag)
				bits |= known.bit;
	}
	return bits;
}

// Writes the list for `bits` to out (room for sizeof(ModFeatureListHead) + 4 * kMaxFeatureTags);
// returns its size.
inline uint32_t WriteModFeatureList(uint32_t bits, unsigned char* out)
{
	ModFeatureListHead head = { kFeatureListMagic, 0, {} };
	for (const ModFeatureTag& known : kModFeatureTags)
		if (bits & known.bit)
		{
			memcpy(out + sizeof(head) + head.count * sizeof(uint32_t), &known.tag, sizeof(known.tag));
			++head.count;
		}
	memcpy(out, &head, sizeof(head));
	return (uint32_t)(sizeof(head) + head.count * sizeof(uint32_t));
}

// ---- TAGGED MESSAGES --------------------------------------------------------------------------------
constexpr uint32_t kTaggedMagic = FourCC("OCIM");
#pragma pack(push, 1)
struct TaggedHead
{
	uint32_t magic;   // kTaggedMagic
	uint32_t tag;     // TaggedTag
};
#pragma pack(pop)
static_assert(sizeof(TaggedHead) == 8, "wire format");

enum TaggedTag : uint32_t
{
	// The song choice's mod-only variant (Audio/RebellionIII.h): one byte, 1 = Rebellion III
	// instead of the Rebellion II the game sent, 0 = not. From the side choosing the song, to match
	// players and spectators with ModFeature_SongVariant.
	TaggedTag_SongVariant = FourCC("R3SV"),
};

// The one payload size (after the TaggedHead) of a tag; -1 for a tag this build does not know.
inline int TaggedPayloadSize(uint32_t tag)
{
	switch (tag)
	{
	case TaggedTag_SongVariant: return 1;
	default: return -1;
	}
}

// The feature a sender must have advertised for its tagged message to be read.
inline uint32_t TaggedRequiredFeature(uint32_t tag)
{
	switch (tag)
	{
	case TaggedTag_SongVariant: return ModFeature_SongVariant;
	default: return 0;
	}
}

// BBCF packets' first two fields must be the packet size
struct Packet
{
	uint16_t __packetSize; // BBCF packets' first two fields must be the packet size, the game performs validation on them upon receiving
	uint16_t packetSize;
	uint16_t version = IM_PACKET_VERSION;
	PacketType packetType;
	uint64_t steamID;
	uint16_t part;
	uint16_t roomMemberIndex;
	uint32_t dataSize;
	unsigned char data[MAX_DATA_SIZE];

	Packet(void* dataSrc, uint16_t dataSize, PacketType packetType, uint16_t roomMemberIndex, uint16_t part = 0)
		: dataSize(dataSize), packetType(packetType), roomMemberIndex(roomMemberIndex), part(part)
	{
		// HeaderSize + dataSize
		packetSize = sizeof(Packet) - MAX_DATA_SIZE + dataSize;
		__packetSize = packetSize;

		if (dataSrc && dataSize)
		{
			memcpy_s(data, MAX_DATA_SIZE, dataSrc, dataSize);
		}
	}

	// A tagged message (PacketType_Tagged): the TaggedHead, then `payload` (size must be the tag's
	// TaggedPayloadSize).
	static Packet Tagged(uint32_t tag, const void* payload, uint16_t payloadSize, uint16_t roomMemberIndex)
	{
		Packet packet(nullptr, 0, PacketType_Tagged, roomMemberIndex);
		const TaggedHead head = { kTaggedMagic, tag };
		memcpy(packet.data, &head, sizeof(head));
		if (payload && payloadSize && payloadSize <= MAX_DATA_SIZE - sizeof(head))
			memcpy(packet.data + sizeof(head), payload, payloadSize);
		packet.dataSize = sizeof(head) + payloadSize;
		packet.packetSize = (uint16_t)(sizeof(Packet) - MAX_DATA_SIZE + packet.dataSize);
		packet.__packetSize = packet.packetSize;
		return packet;
	}
};

// The header agrees with itself: the packet size is the header plus the data size, which fits
// the buffer. Every build of this mod sends packets this way (Packet's constructor). (__packetSize
// is the game's own framing field and is left to the game.)
inline bool IsPacketHeaderConsistent(const Packet* packet)
{
	return packet->dataSize <= (uint32_t)MAX_DATA_SIZE &&
		packet->packetSize == sizeof(Packet) - MAX_DATA_SIZE + packet->dataSize;
}

// A tagged message's tag, when its data is one this build knows: the magic, a known tag and that
// tag's exact size. 0 otherwise. (Whether the sender advertised the feature is the caller's check.)
inline uint32_t ReadTaggedTag(const Packet* packet)
{
	if (packet->packetType != PacketType_Tagged || packet->dataSize < sizeof(TaggedHead) ||
		packet->dataSize > (uint32_t)MAX_DATA_SIZE)
		return 0;
	TaggedHead head;
	memcpy(&head, packet->data, sizeof(head));
	if (head.magic != kTaggedMagic)
		return 0;
	const int size = TaggedPayloadSize(head.tag);
	if (size < 0 || packet->dataSize != sizeof(TaggedHead) + (uint32_t)size)
		return 0;
	return head.tag;
}
