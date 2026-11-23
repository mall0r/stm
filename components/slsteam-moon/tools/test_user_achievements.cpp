// SPDX-License-Identifier: AGPL-3.0-only
// Unit tests for UserAchievements (BKV parsing, snapshot computation, and
// protobuf wire codecs for Player.GetUserAchievements#1 &
// Player.GetAchievementsProgress#1).

#include "../src/feats/user_achievements.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace
{
int g_failures = 0;

void check(bool ok, const char* label)
{
	std::printf("%s: %s\n", ok ? "ok" : "FAIL", label);
	if (!ok) ++g_failures;
}

class BkvBuilder
{
public:
	void beginSubkey(const char* name)
	{
		buf_.push_back(0);
		writeCStr(name);
	}
	void endSubkey() { buf_.push_back(8); }
	void putStr(const char* name, const char* val)
	{
		buf_.push_back(1);
		writeCStr(name);
		writeCStr(val);
	}
	void putInt(const char* name, int32_t val)
	{
		buf_.push_back(2);
		writeCStr(name);
		const uint32_t u = static_cast<uint32_t>(val);
		buf_.push_back(static_cast<uint8_t>(u & 0xffu));
		buf_.push_back(static_cast<uint8_t>((u >> 8) & 0xffu));
		buf_.push_back(static_cast<uint8_t>((u >> 16) & 0xffu));
		buf_.push_back(static_cast<uint8_t>((u >> 24) & 0xffu));
	}
	void putFloat(const char* name, float val)
	{
		buf_.push_back(3);
		writeCStr(name);
		uint32_t u = 0;
		std::memcpy(&u, &val, sizeof(u));
		buf_.push_back(static_cast<uint8_t>(u & 0xffu));
		buf_.push_back(static_cast<uint8_t>((u >> 8) & 0xffu));
		buf_.push_back(static_cast<uint8_t>((u >> 16) & 0xffu));
		buf_.push_back(static_cast<uint8_t>((u >> 24) & 0xffu));
	}
	const std::vector<uint8_t>& data() const { return buf_; }

private:
	void writeCStr(const char* s)
	{
		while (*s) buf_.push_back(static_cast<uint8_t>(*s++));
		buf_.push_back(0);
	}
	std::vector<uint8_t> buf_;
};

std::vector<uint8_t> makeSampleSchema()
{
	BkvBuilder b;
	b.beginSubkey("999001");
	b.putInt("version", 12);
	b.beginSubkey("groups");
		b.beginSubkey("1");
			b.putInt("dlcappid", 999002);
		b.endSubkey();
	b.endSubkey();
	b.beginSubkey("stats");
		b.beginSubkey("1");
			b.putStr("type", "ACHIEVEMENTS");
			b.beginSubkey("bits");
				// Base group (default 0): bit 0 unlocked, bit 1 locked with int progress, bit 2 archived
				b.beginSubkey("0");
					b.putStr("name", "ACH_0");
				b.endSubkey();
				b.beginSubkey("1");
					b.putStr("name", "ACH_1");
					b.beginSubkey("progress");
						b.beginSubkey("value");
							b.putStr("operation", "statvalue");
							b.putStr("operand1", "stat_kills");
						b.endSubkey();
					b.endSubkey();
				b.endSubkey();
				b.beginSubkey("2");
					b.putStr("name", "ACH_ARCHIVED");
					b.putInt("archived", 1);
				b.endSubkey();
				// DLC group 1: bit 3 unlocked (completes DLC group 1!)
				b.beginSubkey("3");
					b.putStr("name", "ACH_DLC_1");
					b.putInt("groupid", 1);
				b.endSubkey();
				// Base group: bit 4 locked with float progress
				b.beginSubkey("4");
					b.putStr("name", "ACH_FLOAT");
					b.beginSubkey("progress");
						b.beginSubkey("value");
							b.putStr("operation", "statvalue");
							b.putStr("operand1", "stat_dist");
						b.endSubkey();
					b.endSubkey();
				b.endSubkey();
			b.endSubkey();
		b.endSubkey();
		b.beginSubkey("2");
			b.putStr("type", "INT");
			b.putStr("name", "stat_kills");
		b.endSubkey();
		b.beginSubkey("3");
			b.putStr("type", "FLOAT");
			b.putStr("name", "stat_dist");
		b.endSubkey();
	b.endSubkey();
	b.endSubkey();
	b.endSubkey();
	return b.data();
}

std::vector<uint8_t> makeSampleUserStats()
{
	BkvBuilder b;
	b.beginSubkey("cache");
		b.putInt("crc", 123456);
		b.beginSubkey("1");
			// bit 0 and bit 3 set => (1 << 0) | (1 << 3) = 9
			b.putInt("data", 9);
			b.beginSubkey("AchievementTimes");
				b.putInt("0", 1700000100);
				b.putInt("3", 1700000500);
			b.endSubkey();
		b.endSubkey();
		b.beginSubkey("2");
			b.putInt("data", 42);
		b.endSubkey();
		b.beginSubkey("3");
			b.putFloat("data", 12.5f);
		b.endSubkey();
	b.endSubkey();
	b.endSubkey();
	return b.data();
}

void testBkvAndSnapshot()
{
	const auto schemaRaw = makeSampleSchema();
	const auto userRaw = makeSampleUserStats();

	UserAchievements::SchemaInfo schema;
	UserAchievements::UserStatsData user;
	check(UserAchievements::parseSchemaBkv(schemaRaw.data(), schemaRaw.size(), schema),
	      "parseSchemaBkv succeeds");
	check(schema.version == 12, "schema version parsed");
	check(schema.achievements.size() == 5, "all 5 schema achievement bits parsed");
	check(schema.groupIsDlc.at(1) == true, "DLC group parsed");
	check(UserAchievements::parseUserStatsBkv(userRaw.data(), userRaw.size(), user),
	      "parseUserStatsBkv succeeds");

	const auto snap = UserAchievements::computeSnapshot(&schema, &user);
	check(snap.hasSchema, "snapshot marks hasSchema");
	check(snap.achievements.size() == 4,
	      "2 unlocked + 1 int progress + 1 float progress = 4 entries");
	check(snap.groups.size() == 2, "2 groups computed (base 0 + DLC 1)");

	// Group 0: bits 0, 1, 4 (bit 2 archived excluded) => 1/3 unlocked, not completed
	check(snap.groups[0].groupId == 0 && !snap.groups[0].isDlc &&
	      snap.groups[0].isAchievable && snap.groups[0].totalAchievements == 3 &&
	      snap.groups[0].completedAchievements == 1 && !snap.groups[0].isCompleted &&
	      snap.groups[0].timeCompleted == 0,
	      "base group 0 summary exact");

	// Group 1 (DLC): bit 3 => 1/1 unlocked, completed with timestamp 1700000500
	check(snap.groups[1].groupId == 1 && snap.groups[1].isDlc &&
	      snap.groups[1].isAchievable && snap.groups[1].totalAchievements == 1 &&
	      snap.groups[1].completedAchievements == 1 && snap.groups[1].isCompleted &&
	      snap.groups[1].timeCompleted == 1700000500u,
	      "DLC group 1 summary exact");

	// Verify internal_keys and progress values
	bool sawBit0 = false, sawBit1 = false, sawBit3 = false, sawBit4 = false;
	for (const auto& a : snap.achievements)
	{
		if (a.internalKey == ((1u << 8) | 0u))
			sawBit0 = a.unlocked && a.unlockTime == 1700000100u;
		else if (a.internalKey == ((1u << 8) | 1u))
			sawBit1 = !a.unlocked && a.hasProgressInt && a.progressInt == 42;
		else if (a.internalKey == ((1u << 8) | 3u))
			sawBit3 = a.unlocked && a.unlockTime == 1700000500u;
		else if (a.internalKey == ((1u << 8) | 4u))
			sawBit4 = !a.unlocked && a.hasProgressFloat &&
			          std::fabs(a.progressFloat - 12.5f) < 1e-5f;
	}
	check(sawBit0, "bit 0 unlocked with timestamp");
	check(sawBit1, "bit 1 locked with int progress=42");
	check(sawBit3, "bit 3 DLC unlocked with timestamp");
	check(sawBit4, "bit 4 locked with float progress=12.5");

	// Schema-less fallback with user stats on disk
	const auto fallbackWithUser = UserAchievements::computeSnapshot(nullptr, &user);
	check(!fallbackWithUser.hasSchema && fallbackWithUser.achievements.size() == 2 &&
	      fallbackWithUser.groups.size() == 1 && fallbackWithUser.groups[0].groupId == 0 &&
	      fallbackWithUser.groups[0].isAchievable &&
	      fallbackWithUser.groups[0].completedAchievements == 2,
	      "schema-less fallback extracts unlocked bits + marks group 0 achievable");

	// Schema-less fallback with no files at all (brand-new game)
	const auto fallbackEmpty = UserAchievements::computeSnapshot(nullptr, nullptr);
	check(!fallbackEmpty.hasSchema && fallbackEmpty.achievements.empty() &&
	      fallbackEmpty.groups.size() == 1 && fallbackEmpty.groups[0].groupId == 0 &&
	      fallbackEmpty.groups[0].isAchievable,
	      "empty fallback still marks group 0 achievable");
}

void testWireCodecs()
{
	// 1. Request parsing
	std::vector<uint8_t> req;
	ProtoWire::putVarintField(req, 1, 76561198280659435ULL);
	ProtoWire::putVarintField(req, 2, 2054970u);
	const auto parsedReq = UserAchievements::parseUserAchievementsRequest(req.data(), req.size());
	check(parsedReq.has_value() && parsedReq->steamId == 76561198280659435ULL &&
	      parsedReq->appId == 2054970u,
	      "parseUserAchievementsRequest parses steamid + appid");

	// 2. Response round-trip with CM schema_version & schema_hash preserved
	const auto schemaRaw = makeSampleSchema();
	const auto userRaw = makeSampleUserStats();
	UserAchievements::SchemaInfo schema;
	UserAchievements::UserStatsData user;
	UserAchievements::parseSchemaBkv(schemaRaw.data(), schemaRaw.size(), schema);
	UserAchievements::parseUserStatsBkv(userRaw.data(), userRaw.size(), user);
	const auto snap = UserAchievements::computeSnapshot(&schema, &user);

	std::vector<uint8_t> cmEmpty;
	ProtoWire::putVarintField(cmEmpty, 2, 12);
	ProtoWire::putVarintField(cmEmpty, 3, 4010685501u);
	const auto meta = UserAchievements::parseUserAchievementsResponseMeta(
		cmEmpty.data(), cmEmpty.size());
	check(meta.schemaVersion == 12 && meta.schemaHash == 4010685501u && !meta.hasGroups,
	      "parseUserAchievementsResponseMeta extracts schema_version & schema_hash");

	const auto resp = UserAchievements::buildUserAchievementsResponse(
		snap, meta.schemaVersion, meta.schemaHash);
	int achCount = 0, grpCount = 0;
	uint32_t outHash = 0;
	int32_t outVer = 0;
	const bool walked = ProtoWire::walk(resp.data(), resp.size(), [&](const ProtoWire::Field& f) {
		if (f.number == 1 && f.wireType == 2) ++achCount;
		else if (f.number == 4 && f.wireType == 2) ++grpCount;
		else if (f.number == 2 && f.wireType == 0)
		{
			std::size_t p = f.valueOff;
			uint64_t v = 0;
			ProtoWire::readVarint(resp.data(), resp.size(), p, v);
			outVer = static_cast<int32_t>(v);
		}
		else if (f.number == 3 && f.wireType == 0)
		{
			std::size_t p = f.valueOff;
			uint64_t v = 0;
			ProtoWire::readVarint(resp.data(), resp.size(), p, v);
			outHash = static_cast<uint32_t>(v);
		}
	});
	check(walked && achCount == 4 && grpCount == 2 && outVer == 12 && outHash == 4010685501u,
	      "buildUserAchievementsResponse wire structure valid");

	// 3. GetAchievementsProgress request (packed appids) + response patch
	std::vector<uint8_t> packedIds;
	ProtoWire::putVarint(packedIds, 1203620u);
	ProtoWire::putVarint(packedIds, 999001u);
	ProtoWire::putVarint(packedIds, 999002u);
	std::vector<uint8_t> progReq;
	ProtoWire::putVarintField(progReq, 1, 76561198280659435ULL);
	UserAchievements::putBytesField(progReq, 3, packedIds.data(), packedIds.size());
	const auto parsedProg = UserAchievements::parseAchievementsProgressRequest(
		progReq.data(), progReq.size());
	check(parsedProg.has_value() && parsedProg->appIds.size() == 3 &&
	      parsedProg->appIds[0] == 1203620u && parsedProg->appIds[1] == 999001u &&
	      parsedProg->appIds[2] == 999002u,
	      "parseAchievementsProgressRequest decodes packed appids");

	// Build a CM response containing owned 1203620 and empty 999001 (omitting 999002)
	std::vector<uint8_t> cmProg;
	{
		std::vector<uint8_t> owned;
		ProtoWire::putVarintField(owned, 1, 1203620u);
		ProtoWire::putVarintField(owned, 2, 35u);
		ProtoWire::putVarintField(owned, 3, 58u);
		UserAchievements::putBytesField(cmProg, 1, owned.data(), owned.size());

		std::vector<uint8_t> localEmpty;
		ProtoWire::putVarintField(localEmpty, 1, 999001u);
		ProtoWire::putVarintField(localEmpty, 2, 0u);
		ProtoWire::putVarintField(localEmpty, 3, 0u);
		UserAchievements::putBytesField(cmProg, 1, localEmpty.data(), localEmpty.size());
	}

	std::unordered_map<uint32_t, UserAchievements::Snapshot> localSnaps;
	localSnaps[999001u] = snap; // 2/4 unlocked total (1/3 base + 1/1 dlc)
	localSnaps[999002u] = snap; // omitted by CM -> should be appended

	const auto patched = UserAchievements::patchAchievementsProgressResponse(
		cmProg.data(), cmProg.size(), localSnaps, 1795000000u);
	check(patched.has_value(), "patchAchievementsProgressResponse returns patched bytes");

	std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> got;
	ProtoWire::walk(patched->data(), patched->size(), [&](const ProtoWire::Field& f) {
		if (f.number == 1 && f.wireType == 2)
		{
			uint32_t app = 0, unl = 0, tot = 0;
			ProtoWire::walk(patched->data() + f.valueOff, f.valueLen,
			                [&](const ProtoWire::Field& sf) {
				if (sf.wireType != 0) return;
				std::size_t p = sf.valueOff;
				uint64_t v = 0;
				ProtoWire::readVarint(patched->data() + f.valueOff, f.valueLen, p, v);
				if (sf.number == 1) app = static_cast<uint32_t>(v);
				else if (sf.number == 2) unl = static_cast<uint32_t>(v);
				else if (sf.number == 3) tot = static_cast<uint32_t>(v);
			});
			got[app] = {unl, tot};
		}
	});
	check(got.size() == 3, "patched progress has all 3 apps");
	check(got[1203620u] == std::make_pair(35u, 58u), "owned app preserved untouched");
	check(got[999001u] == std::make_pair(2u, 4u), "replaced local app shows 2/4");
	check(got[999002u] == std::make_pair(2u, 4u), "omitted local app appended with 2/4");
}

void testDiskLoadAndMalformedInput()
{
	const auto tmpDir = std::filesystem::temp_directory_path() /
		("slsteam_test_ua_" + std::to_string(getpid()));
	std::filesystem::create_directories(tmpDir);

	const auto schemaRaw = makeSampleSchema();
	const auto userRaw = makeSampleUserStats();
	{
		std::ofstream sf(tmpDir / "UserGameStatsSchema_999001.bin", std::ios::binary);
		sf.write(reinterpret_cast<const char*>(schemaRaw.data()),
		         static_cast<std::streamsize>(schemaRaw.size()));
		std::ofstream uf(tmpDir / "UserGameStats_320393707_999001.bin", std::ios::binary);
		uf.write(reinterpret_cast<const char*>(userRaw.data()),
		         static_cast<std::streamsize>(userRaw.size()));
	}

	const auto snap = UserAchievements::loadLocalSnapshot(tmpDir, 320393707u, 999001u);
	check(snap.hasSchema && snap.achievements.size() == 4 && snap.groups.size() == 2,
	      "loadLocalSnapshot reads schema + user stats from disk");

	// Malformed truncated BKV must fail safely without crashing
	const uint8_t junk[] = {0, 'a', 'b', 0, 2, 'x', 0, 1};
	UserAchievements::SchemaInfo badSchema;
	UserAchievements::UserStatsData badUser;
	check(!UserAchievements::parseSchemaBkv(junk, sizeof(junk), badSchema),
	      "truncated schema BKV rejected safely");
	check(!UserAchievements::parseUserStatsBkv(junk, sizeof(junk), badUser),
	      "truncated user stats BKV rejected safely");

	std::error_code ec;
	std::filesystem::remove_all(tmpDir, ec);
}

} // namespace

int main()
{
	testBkvAndSnapshot();
	testWireCodecs();
	testDiskLoadAndMalformedInput();
	if (g_failures)
	{
		std::printf("FAILED: %d check(s)\n", g_failures);
		return 1;
	}
	std::printf("ALL PASSED\n");
	return 0;
}
