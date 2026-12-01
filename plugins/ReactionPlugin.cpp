#include "ReactionPlugin.h"

void ReactionPlugin::initAndStart(const Json::Value& config)
{
	// 初期化処理が必要な場合はここに記述
}

drogon::Task<drogon::HttpResponsePtr> ReactionPlugin::getReactions(const std::string& videoId)
{
	auto dbClient = drogon::app().getDbClient();
	drogon::orm::CoroMapper<drogon_model::playbacq::Videos> videoMapper(dbClient);
	drogon::orm::CoroMapper<drogon_model::playbacq::Reactions> reactionMapper(dbClient);
	try {
		// 動画が存在するか確認
		drogon::orm::Criteria reactionCriteria(drogon_model::playbacq::Videos::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
		auto videoCount = co_await videoMapper.count(reactionCriteria);
		if (videoCount == 0) {
			auto resp = drogon::HttpResponse::newHttpResponse();
			resp->setStatusCode(drogon::HttpStatusCode::k404NotFound);
			resp->setBody("Video not found");
			co_return resp;
		}
		// DBからリアクションを取得
		std::vector<Reaction> all_reactions;
		drogon::orm::Criteria criteria(drogon_model::playbacq::Reactions::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
		auto reactions = co_await reactionMapper.findBy(criteria);

		for (const auto& reaction : reactions) {
			Reaction r;
			r.reaction = *reaction.getEmoji();
			r.timestamp = *reaction.getTimestamp();
			r.userId = *reaction.getUserId();
			r.createdAt = *reaction.getCreatedAt();
			all_reactions.push_back(std::move(r));
		}
		std::sort(all_reactions.begin(), all_reactions.end());

		// Redisから取得
		auto redis = drogon::app().getRedisClient();
		if (!redis) {
			std::cerr << "Failed to get Redis client" << std::endl;
			auto resp = drogon::HttpResponse::newHttpResponse();
			resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
			resp->setBody("Failed to get Redis client");
			co_return resp;
		}
		std::string key = "react:" + videoId;
		std::string flush_key = "react:flushing:" + videoId;
		auto trans = co_await redis->newTransactionCoro();
		co_await trans->execCommandCoro("LRANGE %s 0 -1", key.c_str());
		co_await trans->execCommandCoro("LRANGE %s 0 -1", flush_key.c_str());
		auto results = co_await trans->executeCoro();
		if (results.type() != drogon::nosql::RedisResultType::kArray) {
			auto resp = drogon::HttpResponse::newHttpResponse();
			resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
			resp->setBody("Failed to retrieve reactions from Redis");
			co_return resp;
		}
		std::vector<Reaction> pending_reactions;
		Json::CharReaderBuilder readerBuilder;
		std::unique_ptr<Json::CharReader> reader(readerBuilder.newCharReader());

		for (auto& result : results.asArray()) {
			if (result.type() != drogon::nosql::RedisResultType::kArray)
				continue;
			for (auto& reactionResult : result.asArray()) {
				if (reactionResult.type() != drogon::nosql::RedisResultType::kString)
					continue;

				const std::string raw = reactionResult.asString();
				Json::Value root;
				std::string errs;
				if (!reader->parse(raw.c_str(), raw.c_str() + raw.size(), &root, &errs)) {
					std::cerr << "Failed to parse JSON from Redis: " << errs << std::endl;
					continue;
				}
				Reaction new_reaction;
				new_reaction.reaction = root.get("reaction", "").asString();
				new_reaction.timestamp = root.get("timestamp", 0.0).asDouble();
				new_reaction.userId = root.get("user_id", "").asString();
				new_reaction.createdAt = trantor::Date::fromDbString(root.get("created_at", "").asString());

				pending_reactions.push_back(std::move(new_reaction));
			}
		}
		// 古いものを除外しながらマージ
		std::sort(pending_reactions.begin(), pending_reactions.end(), [](const Reaction& a, const Reaction& b) {
			return a.createdAt < b.createdAt;
			});
		for (auto& pending : pending_reactions) {
			const double left = pending.timestamp - HALF_WINDOW_SECOND;
			const double right = pending.timestamp + HALF_WINDOW_SECOND;
			auto it_begin = std::lower_bound(all_reactions.begin(), all_reactions.end(), left);
			auto it_end = std::upper_bound(all_reactions.begin(), all_reactions.end(), right);

			if (std::distance(it_begin, it_end) <= MAX_REACTIONS_PER_WINDOW) {
				all_reactions.push_back(std::move(pending));
			} else {
				// 上限突破した場合
				auto oldest_it = std::min_element(it_begin, it_end, [](const Reaction& a, const Reaction& b) {
					return a.createdAt < b.createdAt;
					});
				// 古いものを削除して挿入
				all_reactions.erase(oldest_it);
				auto insert_pos = std::upper_bound(all_reactions.begin(), all_reactions.end(), pending);
				all_reactions.insert(insert_pos, std::move(pending));
			}
		}

		// JSONへ変換
		Json::Value jsonResponse(Json::arrayValue);
		for (auto& reaction : all_reactions) {
			Json::Value reactionJson;
			reactionJson["user_id"] = reaction.userId;
			reactionJson["reaction"] = reaction.reaction;
			reactionJson["timestamp"] = reaction.timestamp;
			reactionJson["created_at"] = reaction.createdAt.toDbString();
			jsonResponse.append(std::move(reactionJson));
		}
		auto resp = drogon::HttpResponse::newHttpJsonResponse(jsonResponse);
		resp->setStatusCode(drogon::HttpStatusCode::k200OK);
		co_return resp;
	}
	catch (const std::exception& e) {
		std::cerr << "DB Error: " << e.what() << std::endl;
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
		resp->setBody("Failed to retrieve reactions: " + std::string(e.what()));
		co_return resp;
	}
}

drogon::Task<void> ReactionPlugin::flushReactions()
{
	auto dbClient = drogon::app().getDbClient();
	drogon::orm::CoroMapper<drogon_model::playbacq::Reactions> reactionMapper(dbClient);
	try {
		// Redisから取得
		auto redis = drogon::app().getRedisClient();
		if (!redis) {
			std::cerr << "Failed to get Redis client for flushing reactions" << std::endl;
			co_return;
		}
		// videoId一覧の取得
		std::vector<std::string> videoIds;
		auto popRes = co_await redis->execCommandCoro("SPOP react:pending %d", BATCH_SIZE);
		if (popRes.type() != drogon::nosql::RedisResultType::kArray) {
			std::cerr << "Failed to pop pending video IDs from Redis" << std::endl;
			co_return;
		}
		for (auto& videoIdRes : popRes.asArray()) {
			if (videoIdRes.type() != drogon::nosql::RedisResultType::kString)
				continue;
			videoIds.push_back(videoIdRes.asString());
		}
		// 各videoIdごとにフラッシュ
		Json::CharReaderBuilder readerBuilder;
		std::unique_ptr<Json::CharReader> reader(readerBuilder.newCharReader());
		for (const auto& videoId : videoIds) {
			const std::string key = "react:" + videoId;
			const std::string flush_key = "react:flushing:" + videoId;

			// 前回失敗時の flushing が残っていなければ pending を flushing へ
			auto flushExists = co_await redis->execCommandCoro("EXISTS %s", flush_key.c_str());
			if (flushExists.asInteger() == 0) {
				auto keyExists = co_await redis->execCommandCoro("EXISTS %s", key.c_str());
				if (keyExists.asInteger() == 0) continue;
				co_await redis->execCommandCoro("RENAME %s %s", key.c_str(), flush_key.c_str());
			}
			// flushing の中身を取得
			auto listRes = co_await redis->execCommandCoro("LRANGE %s 0 -1", flush_key.c_str());
			if (listRes.type() != drogon::nosql::RedisResultType::kArray) {
				std::cerr << "Failed to retrieve reactions from Redis for flushing" << std::endl;
				continue;
			}
			std::vector<Reaction> pending_reactions;
			for (const auto& item : listRes.asArray()) {
				if (item.type() != drogon::nosql::RedisResultType::kString)
					continue;
				const std::string raw = item.asString();
				Json::Value root;
				std::string errs;
				if (!reader->parse(raw.c_str(), raw.c_str() + raw.size(), &root, &errs)) {
					std::cerr << "Failed to parse JSON from Redis for flushing: " << errs << std::endl;
					continue;
				}
				Reaction new_reaction;
				new_reaction.reaction = root.get("reaction", "").asString();
				new_reaction.timestamp = root.get("timestamp", 0.0).asDouble();
				new_reaction.userId = root.get("user_id", "").asString();
				new_reaction.createdAt = trantor::Date::fromDbString(root.get("created_at", "").asString());
				pending_reactions.push_back(std::move(new_reaction));
			}
			if (pending_reactions.empty()) {
				co_await redis->execCommandCoro("DEL %s", flush_key.c_str());
				continue;
			}
			std::sort(pending_reactions.begin(), pending_reactions.end(), [](const Reaction& a, const Reaction& b) {
				return a.createdAt < b.createdAt;
				});
			// DB内のデータと比較して古いものを除外
			drogon::orm::Criteria criteria(drogon_model::playbacq::Reactions::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
			auto existing_reactions = co_await reactionMapper.findBy(criteria);
			std::vector<Reaction> existing_reaction_vec;
			for (const auto& existing : existing_reactions) {
				Reaction r;
				r.reactionId = *existing.getReactionId();
				r.reaction = *existing.getEmoji();
				r.timestamp = *existing.getTimestamp();
				r.userId = *existing.getUserId();
				r.createdAt = *existing.getCreatedAt();
				existing_reaction_vec.push_back(std::move(r));
			}
			std::sort(existing_reaction_vec.begin(), existing_reaction_vec.end());
			std::vector<uint64_t> deleteIds;
			for (auto& pending : pending_reactions) {
				const double left = pending.timestamp - HALF_WINDOW_SECOND;
				const double right = pending.timestamp + HALF_WINDOW_SECOND;
				auto it_begin = std::lower_bound(existing_reaction_vec.begin(), existing_reaction_vec.end(), left);
				auto it_end = std::upper_bound(existing_reaction_vec.begin(), existing_reaction_vec.end(), right);

				if (std::distance(it_begin, it_end) > MAX_REACTIONS_PER_WINDOW) {
					// 上限突破した場合は古いものを削除
					auto oldest_it = std::min_element(it_begin, it_end, [](const Reaction& a, const Reaction& b) {
						return a.createdAt < b.createdAt;
						});
					if (oldest_it->reactionId.has_value())
						deleteIds.push_back(oldest_it->reactionId.value());
				}
			}
			// DBに反映
			// 削除
			if (!deleteIds.empty()) {
				drogon::orm::Criteria deleteCriteria(drogon_model::playbacq::Reactions::Cols::_reaction_id, drogon::orm::CompareOperator::In, deleteIds);
				co_await reactionMapper.deleteBy(deleteCriteria);
			}
			// 挿入
			for (auto& pending : pending_reactions) {
				drogon_model::playbacq::Reactions newReaction;
				newReaction.setVideoId(videoId);
				newReaction.setUserId(pending.userId);
				newReaction.setEmoji(pending.reaction);
				newReaction.setTimestamp(pending.timestamp);
				newReaction.setCreatedAt(pending.createdAt);
				co_await reactionMapper.insert(newReaction);
			}
			// 全てが終了したので flushing を削除
			co_await redis->execCommandCoro("DEL %s", flush_key.c_str());
		}
	}
	catch (const std::exception& e) {
		std::cerr << "DB Error: " << e.what() << std::endl;
	}
	co_return;
}

void ReactionPlugin::shutdown()
{
	// 終了処理が必要な場合はここに記述
}