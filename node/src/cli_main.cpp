// matchmesh_cli — a tiny command-line client for poking at a cluster by hand.
//
//   matchmesh_cli --target node-a:50051 enqueue   <player> <rating> <region> <mode>
//   matchmesh_cli --target node-a:50051 get-lobby <player> <rating> <region> <mode>
//   matchmesh_cli --target node-a:50051 cancel    <player> <rating> <region> <mode>
//   matchmesh_cli --target node-a:50051 topology
//
// For get-lobby and cancel, the rating is only used to work out the player's
// skill bracket (and so their queue), exactly as the server does on enqueue.
//
// Prints which node the call went to and which node actually served it, so
// you can watch forwarding happen. Like any well-behaved client, it retries
// UNAVAILABLE (a node is down and its backup is taking over, or the cluster
// is still starting) for up to 10 s. Exits 0 on success, 1 on any error.

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "matchmesh/core/types.hpp"
#include "matchmesh/node/matchmaking_service.hpp"
#include "matchmesh/v1/cluster.grpc.pb.h"
#include "matchmesh/v1/matchmaking.grpc.pb.h"

namespace {

using matchmesh::v1::MatchmakingService;

void print_usage() {
    std::cerr << "usage: matchmesh_cli --target <host:port> <command> <player> <rating> <region> "
                 "<mode>\n"
              << "       matchmesh_cli --target <host:port> topology\n"
              << "commands: enqueue, get-lobby, cancel, topology\n";
}

std::string served_by(const grpc::ClientContext& context) {
    using matchmesh::node::kServedByKey;
    const auto& metadata = context.GetServerInitialMetadata();
    const auto it = metadata.find(grpc::string_ref(kServedByKey.data(), kServedByKey.size()));
    return it == metadata.end() ? "?" : std::string(it->second.data(), it->second.size());
}

void prepare(grpc::ClientContext& context) {
    context.set_wait_for_ready(true);  // tolerate a node that's still starting
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
}

// Makes a call, retrying while the answer is UNAVAILABLE ("try again
// shortly"). `call` gets a fresh context each attempt.
template <typename Call>
grpc::Status with_retries(Call call, int& retries) {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (true) {
        grpc::ClientContext context;
        prepare(context);
        const grpc::Status status = call(context);
        if (status.error_code() != grpc::StatusCode::UNAVAILABLE ||
            std::chrono::steady_clock::now() >= give_up) {
            return status;
        }
        ++retries;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

std::string retried(int retries) {
    if (retries == 0) {
        return "";
    }
    return ", after " + std::to_string(retries) + (retries == 1 ? " retry" : " retries");
}

int report_error(const grpc::Status& status) {
    std::cerr << "error: " << status.error_message() << " (code " << status.error_code() << ")\n";
    return EXIT_FAILURE;
}

// Prints the membership view as the target node sees it.
int show_topology(const std::string& target) {
    const auto stub = matchmesh::v1::ClusterService::NewStub(
        grpc::CreateChannel(target, grpc::InsecureChannelCredentials()));
    matchmesh::v1::GetTopologyResponse response;
    int retries = 0;
    if (const grpc::Status status = with_retries(
            [&](grpc::ClientContext& context) {
                return stub->GetTopology(&context, matchmesh::v1::GetTopologyRequest{},
                                         &response);
            },
            retries);
        !status.ok()) {
        return report_error(status);
    }
    std::cout << "epoch " << response.epoch() << ", coordinator "
              << response.coordinator_node_id() << "  (asked " << target << ")\n";
    for (const auto& node : response.nodes()) {
        std::cout << "  " << node.node_id() << "  " << (node.alive() ? "member" : "DOWN  ")
                  << "  " << node.address() << "\n";
    }
    return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() == 3 && args[0] == "--target" && args[2] == "topology") {
        return show_topology(args[1]);
    }
    if (args.size() != 7 || args[0] != "--target") {
        print_usage();
        return EXIT_FAILURE;
    }
    const std::string& target = args[1];
    const std::string& command = args[2];
    const std::string& player = args[3];
    const std::string& region = args[5];
    const std::string& mode = args[6];
    // Check the command first, so a typo isn't reported as a bad rating.
    if (command != "enqueue" && command != "get-lobby" && command != "cancel") {
        std::cerr << "unknown command: " << command << "\n";
        print_usage();
        return EXIT_FAILURE;
    }
    int rating = 0;
    const std::string& rating_text = args[4];
    // from_chars, unlike stoi, refuses "1300x" instead of reading it as 1300.
    if (const auto [end, error] =
            std::from_chars(rating_text.data(), rating_text.data() + rating_text.size(), rating);
        error != std::errc{} || end != rating_text.data() + rating_text.size()) {
        std::cerr << "rating must be a number\n";
        return EXIT_FAILURE;
    }

    const auto stub = MatchmakingService::NewStub(
        grpc::CreateChannel(target, grpc::InsecureChannelCredentials()));
    int retries = 0;
    std::string server = "?";
    // Calls `rpc` with retries, remembering which node served the last try.
    const auto call = [&](auto rpc) {
        return with_retries(
            [&](grpc::ClientContext& context) {
                const grpc::Status status = rpc(context);
                server = served_by(context);
                return status;
            },
            retries);
    };

    // The queue this player belongs to, as the server would compute it.
    matchmesh::v1::QueueKey queue;
    queue.set_region(region);
    queue.set_game_mode(mode);
    queue.set_skill_bracket(matchmesh::core::skill_bracket_for(rating));
    const std::string queue_name =
        matchmesh::core::to_string(matchmesh::core::make_queue_key(region, mode, rating));

    if (command == "enqueue") {
        matchmesh::v1::EnqueueRequest request;
        // One ID for this join, reused by every retry below, so a retry
        // after a lost reply can't put the player in the queue twice.
        std::random_device device;
        request.set_request_id("cli-" + std::to_string(device()) + std::to_string(device()));
        request.mutable_player()->set_player_id(player);
        request.mutable_player()->set_rating(rating);
        request.set_region(region);
        request.set_game_mode(mode);
        matchmesh::v1::EnqueueResponse response;
        if (const grpc::Status status = call([&](grpc::ClientContext& context) {
                return stub->Enqueue(&context, request, &response);
            });
            !status.ok()) {
            return report_error(status);
        }
        std::cout << "enqueued " << player << " into " << queue_name << "  (asked " << target
                  << ", served by " << server << retried(retries) << ")\n";
        return EXIT_SUCCESS;
    }

    if (command == "get-lobby") {
        matchmesh::v1::GetLobbyRequest request;
        request.set_player_id(player);
        *request.mutable_queue() = queue;
        matchmesh::v1::GetLobbyResponse response;
        if (const grpc::Status status = call([&](grpc::ClientContext& context) {
                return stub->GetLobby(&context, request, &response);
            });
            !status.ok()) {
            return report_error(status);
        }
        std::cout << player << ": " << matchmesh::v1::PlayerStatus_Name(response.status());
        if (response.has_lobby()) {
            std::cout << " " << response.lobby().lobby_id() << " [";
            for (int i = 0; i < response.lobby().players_size(); ++i) {
                std::cout << (i ? ", " : "") << response.lobby().players(i).player_id();
            }
            std::cout << "]";
        }
        std::cout << "  (asked " << target << ", served by " << server << retried(retries)
                  << ")\n";
        return EXIT_SUCCESS;
    }

    if (command == "cancel") {
        matchmesh::v1::CancelRequest request;
        request.set_player_id(player);
        *request.mutable_queue() = queue;
        matchmesh::v1::CancelResponse response;
        if (const grpc::Status status = call([&](grpc::ClientContext& context) {
                return stub->Cancel(&context, request, &response);
            });
            !status.ok()) {
            return report_error(status);
        }
        std::cout << player << (response.cancelled() ? " cancelled" : " was not waiting")
                  << "  (asked " << target << ", served by " << server << retried(retries)
                  << ")\n";
        return EXIT_SUCCESS;
    }

    return EXIT_FAILURE;  // not reached: the command was checked before the rating
}
