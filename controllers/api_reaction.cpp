#include "api_reaction.h"
#include <drogon/orm/CoroMapper.h>
#include <drogon/orm/Criteria.h>
#include <drogon/PubSubService.h>
#include "websocket_reactions.h"
#include "../models/Videos.h"
#include "../plugins/ReactionPlugin.h"

using namespace api;

drogon::Task<drogon::HttpResponsePtr> reactions::getReactions([[maybe_unused]] HttpRequestPtr req, std::string videoId)
{
	co_return co_await drogon::app().getPlugin<ReactionPlugin>()->getReactions(videoId);
}

drogon::Task<drogon::HttpResponsePtr> reactions::postReaction(HttpRequestPtr req, std::string videoId)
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
	if (!(*jsonPtr)["reaction"].isString() || (!(*jsonPtr)["timestamp"].isString() && !(*jsonPtr)["timestamp"].isNumeric())) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Field 'reaction' must be a string and 'timestamp' must be a string or numeric");
		co_return resp;
	}
	double timestamp;
	try {
		timestamp = (*jsonPtr)["timestamp"].isNumeric() ? (*jsonPtr)["timestamp"].asDouble() : std::stod((*jsonPtr)["timestamp"].asString());
	}
	catch (...) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Field 'timestamp' must be a valid number");
		co_return resp;
	}

	std::string reaction = jsonPtr->get("reaction", "").asString();
	if (reaction.empty()) {
		auto resp = drogon::HttpResponse::newHttpResponse();
		resp->setStatusCode(drogon::HttpStatusCode::k400BadRequest);
		resp->setBody("Reaction cannot be empty");
		co_return resp;
	}
	std::string key = "react:" + videoId;
	Json::Value reactionJson;
	reactionJson["reaction"] = reaction;
	reactionJson["timestamp"] = timestamp;
	reactionJson["user_id"] = req->getAttributes()->get<std::string>("userId");
	reactionJson["created_at"] = trantor::Date::now().toDbString();
	Json::StreamWriterBuilder builder;
	builder["indentation"] = ""; // インデントなし
	std::string reactionStr = Json::writeString(builder, reactionJson);
	try {
		auto redis = drogon::app().getRedisClient();
		if (!redis) {
			std::cerr << "Failed to get Redis client" << std::endl;
			auto resp = drogon::HttpResponse::newHttpResponse();
			resp->setStatusCode(drogon::HttpStatusCode::k500InternalServerError);
			resp->setBody("Failed to get Redis client");
			co_return resp;
		}
		std::string pending_key = "react:pending";
		auto trans = co_await redis->newTransactionCoro();
		co_await trans->execCommandCoro("RPUSH %s %s", key.c_str(), reactionStr.c_str());
		co_await trans->execCommandCoro("SADD %s %s", pending_key.c_str(), videoId.c_str());
		co_await trans->executeCoro();

		// WebSocketでリアルタイムに反応を配信
		ReactionController::broadcastToRoom(videoId, reactionStr);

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