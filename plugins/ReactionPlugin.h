#pragma once

#include <drogon/plugins/Plugin.h>
#include <drogon/PubSubService.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpController.h>
#include <drogon/orm/CoroMapper.h>
#include <drogon/orm/Criteria.h>
#include <drogon/utils/coroutine.h>
#include <drogon/nosql/RedisResult.h>
#include <json/json.h>
#include <cstdint>
#include <optional>
#include <vector>
#include "../models/Reactions.h"
#include "../models/Videos.h"


class ReactionPlugin : public drogon::Plugin<ReactionPlugin> {
private:
	// リアクション数は1秒当たり20件まで
	const double HALF_WINDOW_SECOND = 0.5;
	const size_t MAX_REACTIONS_PER_WINDOW = 20;
	const int BATCH_SIZE = 100;

	struct Reaction {
		std::optional<uint64_t> reactionId;
		std::string reaction;
		double timestamp;
		std::string userId;
		trantor::Date createdAt;
		uint8_t sourceTier = 0; // 0: DB, 1: Redis flushing, 2: Redis pending
		uint64_t sequence = 0;  // DBはreaction_id、RedisはLRANGE順

		Json::Value toJson() const {
			Json::Value json;
			json["reaction"] = reaction;
			json["timestamp"] = timestamp;
			json["user_id"] = userId;
			json["created_at"] = createdAt.toDbString();
			return json;
		}

		// デフォルトではtimestampでソート
		bool operator<(const Reaction& other) const {
			return timestamp < other.timestamp;
		}
		bool operator<(double ts) const {
			return timestamp < ts;
		}
		friend bool operator<(double ts, const Reaction& r) {
			return ts < r.timestamp;
		}
	};

	static bool isOlderReaction(const Reaction& a, const Reaction& b);
	static std::vector<Reaction> buildDbReactions(
		const std::vector<drogon_model::playbacq::Reactions>& rows);
	static void appendRedisReactions(
		const drogon::nosql::RedisResult& listResult,
		uint8_t sourceTier,
		Json::CharReader* reader,
		std::vector<Reaction>& out);
	static std::vector<uint64_t> mergeWithWindowLimit(
		std::vector<Reaction>& target,
		std::vector<Reaction>&& pendingReactions,
		double halfWindowSecond,
		size_t maxReactionsPerWindow);
public:
	void initAndStart(const Json::Value& config) override;

	drogon::Task<drogon::HttpResponsePtr> getReactions(const std::string& videoId);
	drogon::Task<void> flushReactions();

	void shutdown() override;
};