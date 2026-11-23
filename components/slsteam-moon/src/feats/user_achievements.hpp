// SPDX-License-Identifier: AGPL-3.0-only
//
// Pure Binary-KeyValues reader and protobuf wire helpers for Steam's modern
// achievement RPCs:
//   - Player.GetUserAchievements#1      (eMsg 151 / 147)
//   - Player.GetAchievementsProgress#1  (eMsg 151 / 147)
//
// Steam's 2026 Library Game Page (PlayBar summary, right-column Achievements
// section, and "View All Achievements" page) renders achievements from
// Player.GetGameAchievements#1 + Player.GetUserAchievements#1 rather than
// Player.GetUserStats#1. For an injected/AdditionalApp that the account does
// not own on Valve's backend, Valve responds to Player.GetUserAchievements#1
// with eresult=OK and empty achievements/groups, causing the UI to hide the
// entire Achievements section.
//
// This module builds the user's real CPlayer_GetUserAchievements_Response and
// patches CPlayer_GetAchievementsProgress_Response from Steam's local stats
// cache (<Steam>/appcache/stats/UserGameStatsSchema_<app>.bin and
// UserGameStats_<account>_<app>.bin), matching Steam's own local
// Achievements.GetUserAchievements#1 format (internal_key = (statId << 8) | bit).
//
// Pure header (no Steam/SDK deps) and unit-testable with a stock g++.

#pragma once

#include "protowire.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace UserAchievements
{

namespace wire = ::ProtoWire;

inline constexpr std::size_t kMaxBkvFileBytes = 4u * 1024u * 1024u;
inline constexpr int kMaxBkvDepth = 32;

// ---------------------------------------------------------------------------
// Protobuf wire write helpers (fixed32 / float / length-delimited)
// ---------------------------------------------------------------------------

inline void putFixed32(std::vector<uint8_t>& out, uint32_t v)
{
	out.push_back(static_cast<uint8_t>(v & 0xffu));
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
	out.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
	out.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

inline void putFixed32Field(std::vector<uint8_t>& out, uint32_t number, uint32_t v)
{
	wire::putVarint(out, (static_cast<uint64_t>(number) << 3) | 5u);
	putFixed32(out, v);
}

inline void putFloatField(std::vector<uint8_t>& out, uint32_t number, float f)
{
	uint32_t bits = 0;
	static_assert(sizeof(bits) == sizeof(f));
	std::memcpy(&bits, &f, sizeof(bits));
	putFixed32Field(out, number, bits);
}

inline void putBytesField(std::vector<uint8_t>& out, uint32_t number,
                          const uint8_t* data, std::size_t len)
{
	wire::putVarint(out, (static_cast<uint64_t>(number) << 3) | 2u);
	wire::putVarint(out, len);
	if (len) out.insert(out.end(), data, data + len);
}

// ---------------------------------------------------------------------------
// Steam Binary KeyValues1 (little-endian) parser for stats & schema files
// ---------------------------------------------------------------------------

namespace bkv
{

enum class Type : uint8_t
{
	Subkey  = 0,
	String  = 1,
	Int32   = 2,
	Float32 = 3,
	Ptr     = 4,
	WString = 5,
	Color   = 6,
	UInt64  = 7,
	End     = 8,
	Int64   = 10,
};

struct Node
{
	std::string name;
	Type type = Type::Subkey;
	std::string strVal;
	int32_t intVal = 0;
	float floatVal = 0.0f;
	uint64_t u64Val = 0;
	std::vector<Node> children;
};

inline bool iequals(std::string_view a, std::string_view b)
{
	if (a.size() != b.size()) return false;
	for (std::size_t i = 0; i < a.size(); ++i)
	{
		unsigned char ca = static_cast<unsigned char>(a[i]);
		unsigned char cb = static_cast<unsigned char>(b[i]);
		if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
		if (ca != cb) return false;
	}
	return true;
}

inline bool parseU32(std::string_view s, uint32_t& out)
{
	if (s.empty()) return false;
	uint32_t v = 0;
	const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
	if (ec != std::errc() || end != s.data() + s.size()) return false;
	out = v;
	return true;
}

inline bool readCStr(const uint8_t* data, std::size_t len, std::size_t& pos, std::string& out)
{
	const std::size_t start = pos;
	while (pos < len && data[pos] != 0) ++pos;
	if (pos >= len) return false;
	out.assign(reinterpret_cast<const char*>(data + start), pos - start);
	++pos; // consume NUL
	return true;
}

inline bool readU32(const uint8_t* data, std::size_t len, std::size_t& pos, uint32_t& out)
{
	if (len - pos < 4) return false;
	out = static_cast<uint32_t>(data[pos]) |
	      (static_cast<uint32_t>(data[pos + 1]) << 8) |
	      (static_cast<uint32_t>(data[pos + 2]) << 16) |
	      (static_cast<uint32_t>(data[pos + 3]) << 24);
	pos += 4;
	return true;
}

inline bool readU64(const uint8_t* data, std::size_t len, std::size_t& pos, uint64_t& out)
{
	uint32_t lo = 0, hi = 0;
	if (!readU32(data, len, pos, lo) || !readU32(data, len, pos, hi)) return false;
	out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
	return true;
}

inline bool parseChildren(const uint8_t* data, std::size_t len, std::size_t& pos,
                          int depth, std::vector<Node>& out)
{
	if (depth > kMaxBkvDepth) return false;
	while (pos < len)
	{
		const uint8_t rawType = data[pos++];
		if (rawType == static_cast<uint8_t>(Type::End))
			return true;

		Node node;
		node.type = static_cast<Type>(rawType);
		if (!readCStr(data, len, pos, node.name)) return false;

		switch (node.type)
		{
		case Type::Subkey:
			if (!parseChildren(data, len, pos, depth + 1, node.children)) return false;
			break;
		case Type::String:
			if (!readCStr(data, len, pos, node.strVal)) return false;
			break;
		case Type::Int32:
		case Type::Ptr:
		case Type::Color:
		{
			uint32_t v = 0;
			if (!readU32(data, len, pos, v)) return false;
			node.intVal = static_cast<int32_t>(v);
			break;
		}
		case Type::Float32:
		{
			uint32_t bits = 0;
			if (!readU32(data, len, pos, bits)) return false;
			std::memcpy(&node.floatVal, &bits, sizeof(node.floatVal));
			break;
		}
		case Type::UInt64:
		case Type::Int64:
			if (!readU64(data, len, pos, node.u64Val)) return false;
			break;
		case Type::WString:
		{
			// UTF-16LE NUL-terminated string (skip safely).
			while (len - pos >= 2)
			{
				const uint16_t ch = static_cast<uint16_t>(data[pos]) |
				                    (static_cast<uint16_t>(data[pos + 1]) << 8);
				pos += 2;
				if (ch == 0) break;
			}
			break;
		}
		default:
			return false;
		}
		out.push_back(std::move(node));
	}
	return true;
}

inline const Node* findChild(const std::vector<Node>& children, std::string_view key)
{
	for (const auto& c : children)
		if (iequals(c.name, key)) return &c;
	return nullptr;
}

} // namespace bkv

// ---------------------------------------------------------------------------
// Parsed schema & user stats models
// ---------------------------------------------------------------------------

enum class StatKind : uint8_t { Unknown, Int, Float, AvgRate, Achievements };

struct StatDef
{
	uint32_t statId = 0;
	StatKind kind = StatKind::Unknown;
};

struct AchievementDef
{
	uint32_t statId = 0;
	uint32_t bitId = 0;
	uint32_t groupId = 0;
	bool archived = false;
	std::string progressStatName;
};

struct SchemaInfo
{
	int32_t version = 0;
	std::unordered_map<uint32_t, bool> groupIsDlc; // groupid -> dlcappid != 0
	std::unordered_map<std::string, StatDef> statsByName;
	std::vector<AchievementDef> achievements;
};

struct UserStatValue
{
	bool isFloat = false;
	int32_t intVal = 0;
	float floatVal = 0.0f;
};

struct UserStatsData
{
	std::unordered_map<uint32_t, UserStatValue> stats;
	// statId -> (bitId -> unlockTime)
	std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> achievementTimes;
	// Stat IDs that carried an AchievementTimes subkey (for schema-less fallback).
	std::unordered_set<uint32_t> achievementStatIds;
};

inline bool parseSchemaBkv(const uint8_t* data, std::size_t len, SchemaInfo& out)
{
	out = {};
	if (!data || !len) return false;
	std::size_t pos = 0;
	std::vector<bkv::Node> top;
	if (!bkv::parseChildren(data, len, pos, 0, top) || top.empty()) return false;
	if (top[0].type != bkv::Type::Subkey) return false;

	const auto& root = top[0].children;
	if (const auto* ver = bkv::findChild(root, "version"))
	{
		if (ver->type == bkv::Type::Int32) out.version = ver->intVal;
		else if (ver->type == bkv::Type::String)
		{
			uint32_t v = 0;
			if (bkv::parseU32(ver->strVal, v)) out.version = static_cast<int32_t>(v);
		}
	}

	if (const auto* groupsNode = bkv::findChild(root, "groups");
	    groupsNode && groupsNode->type == bkv::Type::Subkey)
	{
		for (const auto& g : groupsNode->children)
		{
			uint32_t gid = 0;
			if (g.type != bkv::Type::Subkey || !bkv::parseU32(g.name, gid)) continue;
			bool isDlc = false;
			if (const auto* dlc = bkv::findChild(g.children, "dlcappid"))
			{
				if (dlc->type == bkv::Type::Int32 && dlc->intVal != 0) isDlc = true;
				else if (dlc->type == bkv::Type::String)
				{
					uint32_t d = 0;
					if (bkv::parseU32(dlc->strVal, d) && d != 0) isDlc = true;
				}
			}
			out.groupIsDlc[gid] = isDlc;
		}
	}

	const auto* statsNode = bkv::findChild(root, "stats");
	if (!statsNode || statsNode->type != bkv::Type::Subkey) return true;

	for (const auto& s : statsNode->children)
	{
		uint32_t statId = 0;
		if (s.type != bkv::Type::Subkey || !bkv::parseU32(s.name, statId)) continue;
		const auto* typeNode = bkv::findChild(s.children, "type");
		if (!typeNode || typeNode->type != bkv::Type::String) continue;

		StatKind kind = StatKind::Unknown;
		if (bkv::iequals(typeNode->strVal, "ACHIEVEMENTS")) kind = StatKind::Achievements;
		else if (bkv::iequals(typeNode->strVal, "INT")) kind = StatKind::Int;
		else if (bkv::iequals(typeNode->strVal, "FLOAT")) kind = StatKind::Float;
		else if (bkv::iequals(typeNode->strVal, "AVGRATE")) kind = StatKind::AvgRate;

		if (kind != StatKind::Achievements && kind != StatKind::Unknown)
		{
			if (const auto* nameNode = bkv::findChild(s.children, "name");
			    nameNode && nameNode->type == bkv::Type::String && !nameNode->strVal.empty())
			{
				out.statsByName[nameNode->strVal] = StatDef{statId, kind};
			}
			continue;
		}

		if (kind != StatKind::Achievements) continue;
		const auto* bitsNode = bkv::findChild(s.children, "bits");
		if (!bitsNode || bitsNode->type != bkv::Type::Subkey) continue;

		for (const auto& b : bitsNode->children)
		{
			uint32_t bitId = 0;
			if (b.type != bkv::Type::Subkey || !bkv::parseU32(b.name, bitId) || bitId >= 32)
				continue;

			AchievementDef def;
			def.statId = statId;
			def.bitId = bitId;
			if (const auto* gidNode = bkv::findChild(b.children, "groupid"))
			{
				if (gidNode->type == bkv::Type::Int32 && gidNode->intVal >= 0)
					def.groupId = static_cast<uint32_t>(gidNode->intVal);
				else if (gidNode->type == bkv::Type::String)
					bkv::parseU32(gidNode->strVal, def.groupId);
			}
			if (const auto* archNode = bkv::findChild(b.children, "archived"))
			{
				if (archNode->type == bkv::Type::Int32) def.archived = archNode->intVal != 0;
				else if (archNode->type == bkv::Type::String)
					def.archived = !archNode->strVal.empty() && archNode->strVal != "0";
			}
			if (const auto* progNode = bkv::findChild(b.children, "progress");
			    progNode && progNode->type == bkv::Type::Subkey)
			{
				if (const auto* valNode = bkv::findChild(progNode->children, "value");
				    valNode && valNode->type == bkv::Type::Subkey)
				{
					const auto* opNode = bkv::findChild(valNode->children, "operation");
					const auto* op1Node = bkv::findChild(valNode->children, "operand1");
					if (opNode && opNode->type == bkv::Type::String &&
					    bkv::iequals(opNode->strVal, "statvalue") &&
					    op1Node && op1Node->type == bkv::Type::String &&
					    !op1Node->strVal.empty())
					{
						def.progressStatName = op1Node->strVal;
					}
				}
			}
			out.achievements.push_back(std::move(def));
		}
	}
	return true;
}

inline bool parseUserStatsBkv(const uint8_t* data, std::size_t len, UserStatsData& out)
{
	out = {};
	if (!data || !len) return false;
	std::size_t pos = 0;
	std::vector<bkv::Node> top;
	if (!bkv::parseChildren(data, len, pos, 0, top)) return false;

	const auto* cacheNode = bkv::findChild(top, "cache");
	if (!cacheNode || cacheNode->type != bkv::Type::Subkey) return false;

	for (const auto& s : cacheNode->children)
	{
		uint32_t statId = 0;
		if (s.type != bkv::Type::Subkey || !bkv::parseU32(s.name, statId)) continue;

		if (const auto* dataNode = bkv::findChild(s.children, "data"))
		{
			UserStatValue v;
			if (dataNode->type == bkv::Type::Float32)
			{
				v.isFloat = true;
				v.floatVal = dataNode->floatVal;
				std::memcpy(&v.intVal, &v.floatVal, sizeof(v.intVal));
			}
			else if (dataNode->type == bkv::Type::Int32)
			{
				v.isFloat = false;
				v.intVal = dataNode->intVal;
				std::memcpy(&v.floatVal, &v.intVal, sizeof(v.floatVal));
			}
			out.stats[statId] = v;
		}

		if (const auto* timesNode = bkv::findChild(s.children, "AchievementTimes");
		    timesNode && timesNode->type == bkv::Type::Subkey)
		{
			out.achievementStatIds.insert(statId);
			auto& bitTimes = out.achievementTimes[statId];
			for (const auto& t : timesNode->children)
			{
				uint32_t bitId = 0;
				if (!bkv::parseU32(t.name, bitId) || bitId >= 32) continue;
				if (t.type == bkv::Type::Int32)
					bitTimes[bitId] = static_cast<uint32_t>(t.intVal);
				else if (t.type == bkv::Type::UInt64)
					bitTimes[bitId] = static_cast<uint32_t>(t.u64Val);
			}
		}
	}
	return true;
}

// ---------------------------------------------------------------------------
// Computed snapshot matching CPlayer_GetUserAchievements_Response
// ---------------------------------------------------------------------------

struct AchievementEntry
{
	uint32_t internalKey = 0;
	bool unlocked = false;
	uint32_t unlockTime = 0;
	bool hasProgressInt = false;
	int32_t progressInt = 0;
	bool hasProgressFloat = false;
	float progressFloat = 0.0f;
};

struct GroupEntry
{
	uint32_t groupId = 0;
	bool isDlc = false;
	bool isAchievable = true;
	uint32_t totalAchievements = 0;
	uint32_t completedAchievements = 0;
	bool isCompleted = false;
	uint32_t timeCompleted = 0;
};

struct Snapshot
{
	bool hasSchema = false;
	int32_t schemaVersion = 0;
	std::vector<AchievementEntry> achievements;
	std::vector<GroupEntry> groups;
};

inline Snapshot computeSnapshot(const SchemaInfo* schema, const UserStatsData* user)
{
	Snapshot snap;
	std::map<uint32_t, GroupEntry> groupMap;

	if (schema)
	{
		snap.hasSchema = true;
		snap.schemaVersion = schema->version;
		for (const auto& [gid, isDlc] : schema->groupIsDlc)
		{
			auto& g = groupMap[gid];
			g.groupId = gid;
			g.isDlc = isDlc;
			g.isAchievable = true;
		}

		for (const auto& def : schema->achievements)
		{
			auto& grp = groupMap[def.groupId];
			grp.groupId = def.groupId;
			grp.isAchievable = true;
			if (const auto dlcIt = schema->groupIsDlc.find(def.groupId);
			    dlcIt != schema->groupIsDlc.end())
				grp.isDlc = dlcIt->second;

			uint32_t mask = 0;
			uint32_t unlockTime = 0;
			if (user)
			{
				if (const auto stIt = user->stats.find(def.statId); stIt != user->stats.end())
					mask = static_cast<uint32_t>(stIt->second.intVal);
				if (const auto tmIt = user->achievementTimes.find(def.statId);
				    tmIt != user->achievementTimes.end())
				{
					if (const auto btIt = tmIt->second.find(def.bitId); btIt != tmIt->second.end())
						unlockTime = btIt->second;
				}
			}

			const bool unlocked = ((mask >> def.bitId) & 1u) != 0;
			if (!def.archived)
			{
				++grp.totalAchievements;
				if (unlocked)
				{
					++grp.completedAchievements;
					if (unlockTime > grp.timeCompleted) grp.timeCompleted = unlockTime;
				}
			}

			const uint32_t internalKey = (def.statId << 8) | def.bitId;
			if (unlocked)
			{
				AchievementEntry e;
				e.internalKey = internalKey;
				e.unlocked = true;
				e.unlockTime = unlockTime;
				snap.achievements.push_back(e);
			}
			else if (user && !def.progressStatName.empty())
			{
				if (const auto defIt = schema->statsByName.find(def.progressStatName);
				    defIt != schema->statsByName.end())
				{
					if (const auto valIt = user->stats.find(defIt->second.statId);
					    valIt != user->stats.end())
					{
						if (defIt->second.kind == StatKind::Int)
						{
							if (valIt->second.intVal != 0)
							{
								AchievementEntry e;
								e.internalKey = internalKey;
								e.hasProgressInt = true;
								e.progressInt = valIt->second.intVal;
								snap.achievements.push_back(e);
							}
						}
						else if (defIt->second.kind == StatKind::Float ||
						         defIt->second.kind == StatKind::AvgRate)
						{
							const float fv = valIt->second.isFloat
								? valIt->second.floatVal
								: static_cast<float>(valIt->second.intVal);
							if (std::isfinite(fv) && fv != 0.0f)
							{
								AchievementEntry e;
								e.internalKey = internalKey;
								e.hasProgressFloat = true;
								e.progressFloat = fv;
								snap.achievements.push_back(e);
							}
						}
					}
				}
			}
		}

		for (auto& [gid, grp] : groupMap)
		{
			grp.isCompleted = grp.totalAchievements > 0 &&
			                  grp.completedAchievements >= grp.totalAchievements;
			if (!grp.isCompleted) grp.timeCompleted = 0;
			snap.groups.push_back(grp);
		}
		return snap;
	}

	// Schema-less fallback (e.g. brand-new added game before UserGameStatsSchema
	// is written to disk): extract any unlocked bits from UserGameStats if present,
	// and mark base group 0 as achievable so the UI renders locked achievements
	// fetched from Player.GetGameAchievements#1.
	GroupEntry base;
	base.groupId = 0;
	base.isAchievable = true;
	if (user)
	{
		std::vector<uint32_t> statIds(user->achievementStatIds.begin(),
		                              user->achievementStatIds.end());
		std::sort(statIds.begin(), statIds.end());
		for (const uint32_t statId : statIds)
		{
			uint32_t mask = 0;
			if (const auto stIt = user->stats.find(statId); stIt != user->stats.end())
				mask = static_cast<uint32_t>(stIt->second.intVal);
			const auto tmIt = user->achievementTimes.find(statId);
			for (uint32_t bit = 0; bit < 32; ++bit)
			{
				uint32_t unlockTime = 0;
				if (tmIt != user->achievementTimes.end())
				{
					if (const auto btIt = tmIt->second.find(bit); btIt != tmIt->second.end())
						unlockTime = btIt->second;
				}
				if (((mask >> bit) & 1u) != 0 || unlockTime != 0)
				{
					AchievementEntry e;
					e.internalKey = (statId << 8) | bit;
					e.unlocked = true;
					e.unlockTime = unlockTime;
					snap.achievements.push_back(e);
					++base.completedAchievements;
				}
			}
		}
	}
	snap.groups.push_back(base);
	return snap;
}

// ---------------------------------------------------------------------------
// File loading helper
// ---------------------------------------------------------------------------

inline bool readSmallFile(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
	out.clear();
	std::error_code ec;
	const auto size = std::filesystem::file_size(path, ec);
	if (ec || size == 0 || size > kMaxBkvFileBytes) return false;
	std::ifstream file(path, std::ios::binary);
	if (!file) return false;
	out.resize(static_cast<std::size_t>(size));
	file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
	return file.gcount() == static_cast<std::streamsize>(size);
}

inline Snapshot loadLocalSnapshot(const std::filesystem::path& statsDir,
                                  uint32_t accountId, uint32_t appId)
{
	SchemaInfo schema;
	bool haveSchema = false;
	UserStatsData user;
	bool haveUser = false;

	if (!statsDir.empty())
	{
		std::vector<uint8_t> buf;
		const auto schemaPath = statsDir /
			("UserGameStatsSchema_" + std::to_string(appId) + ".bin");
		if (readSmallFile(schemaPath, buf))
			haveSchema = parseSchemaBkv(buf.data(), buf.size(), schema);

		if (accountId != 0)
		{
			const auto userPath = statsDir /
				("UserGameStats_" + std::to_string(accountId) + "_" +
				 std::to_string(appId) + ".bin");
			if (readSmallFile(userPath, buf))
				haveUser = parseUserStatsBkv(buf.data(), buf.size(), user);
		}
	}

	return computeSnapshot(haveSchema ? &schema : nullptr,
	                       haveUser ? &user : nullptr);
}

// ---------------------------------------------------------------------------
// Protobuf wire codecs for Player.GetUserAchievements#1
// ---------------------------------------------------------------------------

struct UserAchievementsRequest
{
	uint64_t steamId = 0;
	uint32_t appId = 0;
};

// CPlayer_GetUserAchievements_Request { uint64 steamid = 1; uint32 appid = 2; }
inline std::optional<UserAchievementsRequest> parseUserAchievementsRequest(
	const uint8_t* data, std::size_t len)
{
	UserAchievementsRequest req{};
	bool appSeen = false, steamSeen = false, valid = true;
	const bool walked = wire::walk(data, len, [&](const wire::Field& f) {
		if (f.number != 1 && f.number != 2) return;
		bool& seen = (f.number == 1) ? steamSeen : appSeen;
		if (seen || f.wireType != 0) { valid = false; return; }
		seen = true;
		std::size_t p = f.valueOff;
		uint64_t v = 0;
		if (!wire::readVarint(data, len, p, v)) { valid = false; return; }
		if (f.number == 1) req.steamId = v;
		else
		{
			if (!v || v > UINT32_MAX) { valid = false; return; }
			req.appId = static_cast<uint32_t>(v);
		}
	});
	if (!walked || !valid || !appSeen) return std::nullopt;
	return req;
}

struct ResponseMeta
{
	std::optional<int32_t> schemaVersion;
	std::optional<uint32_t> schemaHash;
	bool hasGroups = false;
};

// Inspect CPlayer_GetUserAchievements_Response fields:
//   achievements(1), schema_version(2, int32), schema_hash(3, uint32), groups(4)
inline ResponseMeta parseUserAchievementsResponseMeta(const uint8_t* data, std::size_t len)
{
	ResponseMeta meta;
	if (!data || !len) return meta;
	wire::walk(data, len, [&](const wire::Field& f) {
		if (f.number == 2 && f.wireType == 0)
		{
			std::size_t p = f.valueOff;
			uint64_t v = 0;
			if (wire::readVarint(data, len, p, v))
				meta.schemaVersion = static_cast<int32_t>(v);
		}
		else if (f.number == 3 && f.wireType == 0)
		{
			std::size_t p = f.valueOff;
			uint64_t v = 0;
			if (wire::readVarint(data, len, p, v))
				meta.schemaHash = static_cast<uint32_t>(v);
		}
		else if (f.number == 4 && f.wireType == 2)
		{
			meta.hasGroups = true;
		}
	});
	return meta;
}

inline std::vector<uint8_t> buildUserAchievementsResponse(
	const Snapshot& snap,
	std::optional<int32_t> cmSchemaVersion,
	std::optional<uint32_t> cmSchemaHash)
{
	std::vector<uint8_t> out;
	std::vector<uint8_t> sub;

	for (const auto& a : snap.achievements)
	{
		sub.clear();
		wire::putVarintField(sub, 1, a.internalKey);
		if (a.unlocked)
		{
			wire::putVarintField(sub, 2, 1);
			if (a.unlockTime != 0)
				putFixed32Field(sub, 3, a.unlockTime);
		}
		else if (a.hasProgressInt)
		{
			wire::putVarintField(sub, 4,
				static_cast<uint64_t>(static_cast<int64_t>(a.progressInt)));
		}
		else if (a.hasProgressFloat)
		{
			putFloatField(sub, 5, a.progressFloat);
		}
		putBytesField(out, 1, sub.data(), sub.size());
	}

	if (cmSchemaVersion.has_value())
		wire::putVarintField(out, 2,
			static_cast<uint64_t>(static_cast<int64_t>(*cmSchemaVersion)));
	else if (snap.hasSchema && snap.schemaVersion != 0)
		wire::putVarintField(out, 2,
			static_cast<uint64_t>(static_cast<int64_t>(snap.schemaVersion)));

	if (cmSchemaHash.has_value())
		wire::putVarintField(out, 3, *cmSchemaHash);

	for (const auto& g : snap.groups)
	{
		sub.clear();
		wire::putVarintField(sub, 1, g.groupId);
		wire::putVarintField(sub, 2, g.isAchievable ? 1u : 0u);
		wire::putVarintField(sub, 3, g.completedAchievements);
		wire::putVarintField(sub, 4, g.isCompleted ? 1u : 0u);
		putFixed32Field(sub, 9, g.timeCompleted);
		putBytesField(out, 4, sub.data(), sub.size());
	}

	return out;
}

// ---------------------------------------------------------------------------
// Protobuf wire codecs for Player.GetAchievementsProgress#1
// ---------------------------------------------------------------------------

struct AchievementsProgressRequest
{
	uint64_t steamId = 0;
	std::vector<uint32_t> appIds;
};

// CPlayer_GetAchievementsProgress_Request:
//   uint64 steamid = 1; string language = 2; repeated uint32 appids = 3;
inline std::optional<AchievementsProgressRequest> parseAchievementsProgressRequest(
	const uint8_t* data, std::size_t len)
{
	AchievementsProgressRequest req;
	bool valid = true;
	const bool walked = wire::walk(data, len, [&](const wire::Field& f) {
		if (f.number == 1)
		{
			if (f.wireType != 0) { valid = false; return; }
			std::size_t p = f.valueOff;
			uint64_t v = 0;
			if (!wire::readVarint(data, len, p, v)) { valid = false; return; }
			req.steamId = v;
		}
		else if (f.number == 3)
		{
			if (f.wireType == 0)
			{
				std::size_t p = f.valueOff;
				uint64_t v = 0;
				if (!wire::readVarint(data, len, p, v) || v > UINT32_MAX) { valid = false; return; }
				if (v != 0) req.appIds.push_back(static_cast<uint32_t>(v));
			}
			else if (f.wireType == 2)
			{
				std::size_t p = f.valueOff;
				const std::size_t end = f.valueOff + f.valueLen;
				while (p < end)
				{
					uint64_t v = 0;
					if (!wire::readVarint(data, end, p, v) || v > UINT32_MAX)
					{
						valid = false;
						return;
					}
					if (v != 0) req.appIds.push_back(static_cast<uint32_t>(v));
				}
			}
		}
	});
	if (!walked || !valid || req.appIds.empty()) return std::nullopt;
	return req;
}

inline std::vector<uint8_t> buildAchievementProgressEntry(
	uint32_t appId, const Snapshot& snap, uint32_t cacheTime)
{
	uint32_t total = 0, unlocked = 0;
	uint32_t baseTotal = 0;
	uint32_t groupsTotalBase = 0, groupsCompletedBase = 0;
	uint32_t groupsTotalDlc = 0, groupsCompletedDlc = 0;

	for (const auto& g : snap.groups)
	{
		if (g.totalAchievements == 0) continue;
		total += g.totalAchievements;
		unlocked += g.completedAchievements;
		if (g.isDlc)
		{
			++groupsTotalDlc;
			if (g.isCompleted) ++groupsCompletedDlc;
		}
		else
		{
			baseTotal += g.totalAchievements;
			++groupsTotalBase;
			if (g.isCompleted) ++groupsCompletedBase;
		}
	}

	const float pct = total > 0
		? (100.0f * static_cast<float>(unlocked) / static_cast<float>(total))
		: 0.0f;
	const bool allUnlocked = total > 0 && unlocked >= total;

	std::vector<uint8_t> sub;
	wire::putVarintField(sub, 1, appId);
	wire::putVarintField(sub, 2, unlocked);
	wire::putVarintField(sub, 3, total);
	putFloatField(sub, 4, pct);
	wire::putVarintField(sub, 5, allUnlocked ? 1u : 0u);
	wire::putVarintField(sub, 6, cacheTime);
	wire::putVarintField(sub, 7, 1u); // vetted = true
	wire::putVarintField(sub, 8, groupsCompletedBase);
	wire::putVarintField(sub, 9, groupsTotalBase);
	wire::putVarintField(sub, 10, groupsCompletedDlc);
	wire::putVarintField(sub, 11, groupsTotalDlc);
	wire::putVarintField(sub, 12, baseTotal);
	return sub;
}

inline uint32_t snapshotTotalAchievements(const Snapshot& snap)
{
	uint32_t total = 0;
	for (const auto& g : snap.groups) total += g.totalAchievements;
	return total;
}

// Replace/append entries in CPlayer_GetAchievementsProgress_Response for apps
// present in `localSnaps` (with total > 0), keeping all other apps intact.
inline std::optional<std::vector<uint8_t>> patchAchievementsProgressResponse(
	const uint8_t* cmData, std::size_t cmLen,
	const std::unordered_map<uint32_t, Snapshot>& localSnaps,
	uint32_t cacheTime)
{
	if (localSnaps.empty()) return std::nullopt;
	std::vector<uint8_t> out;
	std::unordered_set<uint32_t> replaced;
	bool modified = false;

	auto extractAppId = [](const uint8_t* d, std::size_t l) -> uint32_t {
		uint32_t id = 0;
		wire::walk(d, l, [&](const wire::Field& f) {
			if (f.number == 1 && f.wireType == 0)
			{
				std::size_t p = f.valueOff;
				uint64_t v = 0;
				if (wire::readVarint(d, l, p, v) && v <= UINT32_MAX)
					id = static_cast<uint32_t>(v);
			}
		});
		return id;
	};

	if (cmData && cmLen)
	{
		if (!wire::walk(cmData, cmLen, [&](const wire::Field& f) {
			if (f.number == 1 && f.wireType == 2)
			{
				const uint32_t appId = extractAppId(cmData + f.valueOff, f.valueLen);
				if (const auto it = localSnaps.find(appId);
				    it != localSnaps.end() && snapshotTotalAchievements(it->second) > 0)
				{
					const auto entry = buildAchievementProgressEntry(appId, it->second, cacheTime);
					putBytesField(out, 1, entry.data(), entry.size());
					replaced.insert(appId);
					modified = true;
					return;
				}
			}
			out.insert(out.end(), cmData + f.start, cmData + f.end);
		}))
		{
			return std::nullopt;
		}
	}

	// Deterministic append order for any local app Valve omitted from the batch.
	std::vector<uint32_t> remaining;
	for (const auto& [appId, snap] : localSnaps)
	{
		if (!replaced.contains(appId) && snapshotTotalAchievements(snap) > 0)
			remaining.push_back(appId);
	}
	std::sort(remaining.begin(), remaining.end());
	for (const uint32_t appId : remaining)
	{
		const auto entry = buildAchievementProgressEntry(appId, localSnaps.at(appId), cacheTime);
		putBytesField(out, 1, entry.data(), entry.size());
		modified = true;
	}

	if (!modified) return std::nullopt;
	return out;
}

} // namespace UserAchievements
