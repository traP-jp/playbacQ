#include "ReactionPlugin.h"
#include <algorithm>
#include <iostream>
#include <iterator>
#include <memory>
#include <tuple>

bool ReactionPlugin::isOlderReaction(const Reaction& a, const Reaction& b)
{
	// 由来(DB -> flushing -> pending)を優先し、同一秒内はreaction_id / LRANGE順でLILO順序を保証する
	return std::tie(a.sourceTier, a.createdAt, a.sequence)
		< std::tie(b.sourceTier, b.createdAt, b.sequence);
}

std::vector<ReactionPlugin::Reaction> ReactionPlugin::buildDbReactions(
	const std::vector<drogon_model::playbacq::Reactions>& rows)
{
	std::vector<Reaction> result;
	result.reserve(rows.size());
	for (const auto& row : rows) {
		Reaction r;
		if (row.getReactionId()) {
			r.reactionId = static_cast<uint64_t>(*row.getReactionId());
			r.sequence = r.reactionId.value();
		}
		r.reaction = *row.getEmoji();
		r.timestamp = *row.getTimestamp();
		r.userId = *row.getUserId();
		r.createdAt = *row.getCreatedAt();
		r.sourceTier = 0;
		result.push_back(std::move(r));
	}
	std::sort(result.begin(), result.end());
	return result;
}

void ReactionPlugin::appendRedisReactions(
	const drogon::nosql::RedisResult& listResult,
	uint8_t sourceTier,
	Json::CharReader* reader,
	std::vector<Reaction>& out)
{
	if (listResult.type() != drogon::nosql::RedisResultType::kArray)
		return;
	uint64_t index = 0;
	for (const auto& item : listResult.asArray()) {
		if (item.type() != drogon::nosql::RedisResultType::kString)
			continue;

		const std::string raw = item.asString();
		Json::Value root;
		std::string errs;
		if (!reader->parse(raw.c_str(), raw.c_str() + raw.size(), &root, &errs)) {
			std::cerr << "Failed to parse JSON from Redis: " << errs << std::endl;
			continue;
		}
		Reaction newReaction;
		newReaction.reaction = root.get("reaction", "").asString();
		newReaction.timestamp = root.get("timestamp", 0.0).asDouble();
		newReaction.userId = root.get("user_id", "").asString();
		newReaction.createdAt = trantor::Date::fromDbString(root.get("created_at", "").asString());
		newReaction.sourceTier = sourceTier;
		newReaction.sequence = index++;

		out.push_back(std::move(newReaction));
	}
}

std::vector<uint64_t> ReactionPlugin::mergeWithWindowLimit(
	std::vector<Reaction>& target,
	std::vector<Reaction>&& pendingReactions,
	double halfWindowSecond,
	size_t maxReactionsPerWindow)
{
	std::vector<uint64_t> deleteIds;
	std::sort(pendingReactions.begin(), pendingReactions.end(), isOlderReaction);

	for (auto& pending : pendingReactions) {
		if (maxReactionsPerWindow == 0)
			continue;
		const double left = pending.timestamp - halfWindowSecond;
		const double right = pending.timestamp + halfWindowSecond;
		while (true) {
			auto it_begin = std::lower_bound(target.begin(), target.end(), left);
			auto it_end = std::upper_bound(target.begin(), target.end(), right);
			if (static_cast<size_t>(std::distance(it_begin, it_end)) < maxReactionsPerWindow) {
				break;
			}
			// 上限到達時はウィンドウ内で最も古いリアクションを削除
			auto oldest_it = std::min_element(it_begin, it_end, isOlderReaction);
			if (oldest_it->reactionId.has_value()) {
				deleteIds.push_back(oldest_it->reactionId.value());
			}
			target.erase(oldest_it);
		}
		auto insert_pos = std::upper_bound(target.begin(), target.end(), pending);
		target.insert(insert_pos, std::move(pending));
	}
	return deleteIds;
}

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
		drogon::orm::Criteria criteria(drogon_model::playbacq::Reactions::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
		auto reactions = co_await reactionMapper.findBy(criteria);
		auto all_reactions = buildDbReactions(reactions);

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
		co_await trans->execCommandCoro("LRANGE %s 0 -1", flush_key.c_str());
		co_await trans->execCommandCoro("LRANGE %s 0 -1", key.c_str());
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

		auto resultArray = results.asArray();
		if (resultArray.size() > 0) {
			appendRedisReactions(resultArray[0], 1, reader.get(), pending_reactions);
		}
		if (resultArray.size() > 1) {
			appendRedisReactions(resultArray[1], 2, reader.get(), pending_reactions);
		}
		// 古いものを除外しながらマージ
		mergeWithWindowLimit(all_reactions, std::move(pending_reactions), HALF_WINDOW_SECOND, MAX_REACTIONS_PER_WINDOW);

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
			appendRedisReactions(listRes, 1, reader.get(), pending_reactions);
			if (pending_reactions.empty()) {
				co_await redis->execCommandCoro("DEL %s", flush_key.c_str());
				continue;
			}
			// DB内のデータと比較して古いものを除外
			drogon::orm::Criteria criteria(drogon_model::playbacq::Reactions::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
			auto existing_reactions = co_await reactionMapper.findBy(criteria);
			auto existing_reaction_vec = buildDbReactions(existing_reactions);
			auto deleteIds = mergeWithWindowLimit(
				existing_reaction_vec,
				std::move(pending_reactions),
				HALF_WINDOW_SECOND,
				MAX_REACTIONS_PER_WINDOW);
			// DBに反映
			// 削除
			if (!deleteIds.empty()) {
				drogon::orm::Criteria deleteCriteria(drogon_model::playbacq::Reactions::Cols::_reaction_id, drogon::orm::CompareOperator::In, deleteIds);
				co_await reactionMapper.deleteBy(deleteCriteria);
			}
			// 挿入 (reaction_idが作成順と一致するよう元の到着順で挿入)
			std::vector<const Reaction*> reactionsToInsert;
			for (const auto& r : existing_reaction_vec) {
				if (!r.reactionId.has_value()) {
					reactionsToInsert.push_back(&r);
				}
			}
			std::sort(reactionsToInsert.begin(), reactionsToInsert.end(), [](const Reaction* a, const Reaction* b) {
				return isOlderReaction(*a, *b);
				});
			for (const auto* pending : reactionsToInsert) {
				drogon_model::playbacq::Reactions newReaction;
				newReaction.setVideoId(videoId);
				newReaction.setUserId(pending->userId);
				newReaction.setEmoji(pending->reaction);
				newReaction.setTimestamp(pending->timestamp);
				newReaction.setCreatedAt(pending->createdAt);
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