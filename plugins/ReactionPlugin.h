#pragma once

#include <drogon/plugins/Plugin.h>
#include <drogon/PubSubService.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpController.h>
#include <drogon/orm/CoroMapper.h>
#include <drogon/orm/Criteria.h>
#include <drogon/utils/coroutine.h>
#include <json/json.h>
#include "../models/Reactions.h"
#include "../models/Videos.h"


class ReactionPlugin : public drogon::Plugin<ReactionPlugin> {
private:
	// リアクション数は1秒当たり20件まで
	const double HALF_WINDOW_SECOND = 1.0;
	const size_t MAX_REACTIONS_PER_WINDOW = 10;
	const int BATCH_SIZE = 100;

	struct Reaction {
		std::optional<uint64_t> reactionId;
		std::string reaction;
		double timestamp;
		std::string userId;
		trantor::Date createdAt;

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
public:
	void initAndStart(const Json::Value& config) override;

	drogon::Task<drogon::HttpResponsePtr> getReactions(const std::string& videoId);
	drogon::Task<void> flushReactions();

	void shutdown() override;
};