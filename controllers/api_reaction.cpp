#include "api_reaction.h"
#include <drogon/orm/CoroMapper.h>
#include <drogon/orm/Criteria.h>
#include <drogon/PubSubService.h>
#include "../models/Reactions.h"
#include "../models/Videos.h"

using namespace api;

drogon::Task<drogon::HttpResponsePtr>  reactions::getReactions([[maybe_unused]] HttpRequestPtr req, std::string videoId)
{
	auto dbClient = drogon::app().getDbClient();
	drogon::orm::CoroMapper<drogon_model::playbacq::Reactions> reactionMapper(dbClient);
	try {
		// 動画が存在するか確認
		drogon::orm::Criteria reactionCriteria(drogon_model::playbacq::Reactions::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
		auto videoCount = co_await reactionMapper.count(reactionCriteria);
		if (videoCount == 0) {
			auto resp = drogon::HttpResponse::newHttpResponse();
			resp->setStatusCode(drogon::HttpStatusCode::k404NotFound);
			resp->setBody("Video not found");
			co_return resp;
		}
		// TODO: Redisに積まれたものも確認する！
		// リアクションを取得
		drogon::orm::Criteria criteria(drogon_model::playbacq::Reactions::Cols::_video_id, drogon::orm::CompareOperator::EQ, videoId);
		auto reactions = co_await reactionMapper.findBy(criteria);
		Json::Value jsonResponse(Json::arrayValue);
		for (const auto& reaction : reactions) {
			jsonResponse.append(reaction.toJson());
		}
		co_return drogon::HttpResponse::newHttpJsonResponse(jsonResponse);
	}
	catch (const std::exception& e) {
		std::cerr << "DB Error: " << e.what() << std::endl;
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
		resp->setBody("Failed to retrieve reactions: " + std::string(e.what()));
		co_return resp;
	}
}

drogon::Task<drogon::HttpResponsePtr>  reactions::postReaction(HttpRequestPtr req, std::string videoId)
{
	auto jsonPtr = req->getJsonObject();
	if (!jsonPtr) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Invalid JSON format");
		co_return resp;
	}
	if (!jsonPtr->isMember("reaction") || !jsonPtr->isMember("timestamp")) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Missing required fields: reaction and timestamp");
		co_return resp;
	}
	if (!(*jsonPtr)["reaction"].isString() || (*jsonPtr)["timestamp"].isObject() || (*jsonPtr)["timestamp"].isArray()) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Field 'reaction' must be a string and 'timestamp' must be a string or numeric");
		co_return resp;
	}
	std::string reaction = jsonPtr->get("reaction", "").asString();
	std::string timestamp_str = jsonPtr->get("timestamp", "").asString();
	if (reaction.empty() || timestamp_str.empty()) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Reaction and timestamp cannot be empty");
		co_return resp;
	}
	std::string key = "react:" + videoId;
	Json::Value reactionJson;
	reactionJson["reaction"] = reaction;
	reactionJson["timestamp"] = timestamp_str;
	reactionJson["user_id"] = req->getAttributes()->get<std::string>("userId");
	try {
		auto redis = drogon::app().getRedisClient();
		if (!redis) {
			std::cerr << "Failed to get Redis client" << std::endl;
			auto resp = drogon::HttpResponse::newHttpResponse();
			resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
			resp->setBody("Failed to get Redis client");
			co_return resp;
		}
		// TODO: いい感じに最適化！
		co_await redis->execCommandCoro("RPUSH %s %s", key.c_str(), reactionJson.toStyledString().c_str());
		co_await redis->execCommandCoro("SADD react:video_sets %s", videoId.c_str());

		auto resp = drogon::HttpResponse::newHttpJsonResponse(Json::objectValue);
		resp->setStatusCode(drogon::HttpStatusCode::k200OK);
		co_return resp;
	}
	catch (const std::exception& e) {
		std::cerr << "DB Error: " << e.what() << std::endl;
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
		resp->setBody("Failed to create reaction: " + std::string(e.what()));
		co_return resp;
	}
}