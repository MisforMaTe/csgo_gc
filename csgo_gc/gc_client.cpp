#include "stdafx.h"
#include "gc_client.h"
#include "config.h"
#include "gc_message.h"
#include "graffiti.h"
#include "inventory_messages.h"
#include "keyvalue.h"
#include "networking_shared.h"
#include "random.h"

#include "base_gcmessages.pb.h"
#include "cstrike15_gcmessages.pb.h"
#include "econ_gcmessages.pb.h"
#include "gcsdk_gcmessages.pb.h"
#include "gcsystemmsgs.pb.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#undef SendMessage
#pragma comment(lib, "ws2_32.lib")
#endif

// FIXME: add to protos?
constexpr int k_EMsgGCRequestInventoryRefresh = 1050;

// Stage 1 tournament experiment. Active only if csgo_gc/tournament.txt exists.
// The file holds "key value" lines, so ids can be changed without rebuilding.
struct TestTeam
{
    int id;
    std::string tag, flag, name;
};

struct TestEvent
{
    int id;
    std::string tag, name;
};

struct TestTournament
{
    bool enabled{};
    int eventId{ 13 };
    std::string eventTag{ "bos2018" };
    std::string eventName{ "2018 ELEAGUE Boston" };
    int stageId{ 1 };
    std::string stageName{ "Preliminary Stage" };
    int stage2Id{ 2 }; // picking this stage in the menu makes the match a BO3
    std::string stage2Name{ "Grand Final" };
    TestTeam mine{ 31, "vp", "PL", "Virtus.Pro" };
    TestTeam enemy{ 6, "fntc", "SE", "Fnatic" };
    std::string hubIp; // the PC running hub.py and srcds, use its LAN address
    std::vector<TestTeam> others; // more teams for the opponent list, "team" lines
    std::string raw; // the file's text, to notice edits
    std::vector<TestEvent> events; // events to switch between
};

// "reservation port map gametype" of a match this player can get back into, or empty
static std::string s_ongoingMatch;

// picking this stage makes the picked opponent your own team instead
// stages above it switch event, their id is this plus the event id
static constexpr int PlayAsStageId = 100;

// when to end a search that was only a menu choice, 0 if none
static time_t s_stopSearchAt;

static void FillReserve(CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve &reserve,
    const std::string &hubIp, const std::string &details, uint32_t accountId)
{
    uint64_t reservationId = 0;
    int port = 0;
    std::string map;
    uint32_t gameType = 0;
    std::istringstream words{ details };
    words >> reservationId >> port >> map >> gameType;

    unsigned a = 0, b = 0, c = 0, d = 0;
    sscanf(hubIp.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d);

    reserve.set_reservationid(reservationId);
    reserve.set_direct_udp_ip((a << 24) | (b << 16) | (c << 8) | d);
    reserve.set_direct_udp_port(port);
    reserve.set_server_address(std::format("{}:{}", hubIp, port));
    reserve.set_map(map);
    auto *reservation = reserve.mutable_reservation();
    reservation->add_account_ids(accountId);
    reservation->set_game_type(gameType);
    reservation->set_match_id(1);
}

// connection to hub.py, which holds the draft both lobbies see
namespace Hub
{
#ifdef _WIN32
static SOCKET s_socket = INVALID_SOCKET;
static std::string s_buffer;
static time_t s_nextTry;

static void Disconnect()
{
    if (s_socket != INVALID_SOCKET)
    {
        closesocket(s_socket);
        s_socket = INVALID_SOCKET;
    }
    s_buffer.clear();
}

static void Send(const std::string &line)
{
    std::string data = line + "\n";
    if (s_socket == INVALID_SOCKET || send(s_socket, data.data(), static_cast<int>(data.size()), 0) <= 0)
    {
        Platform::Print("TEST: not connected to the hub, is hub.py running?\n");
        Disconnect();
    }
}

static void Connect(const std::string &ip, const std::string &hello)
{
    if (s_socket != INVALID_SOCKET || ip.empty() || time(nullptr) < s_nextTry)
    {
        return;
    }
    s_nextTry = time(nullptr) + 5;

    static WSADATA data;
    static int started = WSAStartup(MAKEWORD(2, 2), &data);
    if (started != 0)
    {
        return;
    }

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    u_long nonBlocking = 1;
    ioctlsocket(sock, FIONBIO, &nonBlocking);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(27100);
    inet_pton(AF_INET, ip.c_str(), &address.sin_addr);
    connect(sock, reinterpret_cast<sockaddr *>(&address), sizeof(address));

    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(sock, &writable);
    timeval timeout{ 0, 200000 };
    if (select(0, nullptr, &writable, nullptr, &timeout) != 1)
    {
        closesocket(sock);
        return;
    }

    s_socket = sock;
    Platform::Print("TEST: connected to the hub\n");
    Send(hello);
}

// complete lines received since the last call
static std::vector<std::string> Poll()
{
    std::vector<std::string> lines;
    if (s_socket == INVALID_SOCKET)
    {
        return lines;
    }

    char chunk[1024];
    int received = recv(s_socket, chunk, sizeof(chunk), 0);
    if (received == 0 || (received < 0 && WSAGetLastError() != WSAEWOULDBLOCK))
    {
        Disconnect();
        return lines;
    }
    if (received > 0)
    {
        s_buffer.append(chunk, received);
    }

    size_t end;
    while ((end = s_buffer.find('\n')) != std::string::npos)
    {
        lines.push_back(s_buffer.substr(0, end));
        s_buffer.erase(0, end + 1);
    }
    return lines;
}
#else
static void Send(const std::string &) {}
static void Connect(const std::string &, const std::string &) {}
static std::vector<std::string> Poll() { return {}; }
#endif
}

// each line is "key value", the value may contain spaces
static bool ReadTournamentFile(const std::filesystem::path &path, TestTournament &t)
{
    std::ifstream file{ path };
    if (!file.is_open())
    {
        return false;
    }

    std::string line;
    while (std::getline(file, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        t.raw += line + '\n';
        size_t space = line.find(' ');
        if (space == std::string::npos) continue;

        std::string key = line.substr(0, space);
        std::string value = line.substr(space + 1);
        int number = atoi(value.c_str());

        if (key == "event_id") t.eventId = number;
        else if (key == "event_tag") t.eventTag = value;
        else if (key == "event_name") t.eventName = value;
        else if (key == "stage_id") t.stageId = number;
        else if (key == "stage_name") t.stageName = value;
        else if (key == "stage2_id") t.stage2Id = number;
        else if (key == "stage2_name") t.stage2Name = value;
        else if (key == "my_team_id") t.mine.id = number;
        else if (key == "my_team_tag") t.mine.tag = value;
        else if (key == "my_team_flag") t.mine.flag = value;
        else if (key == "my_team_name") t.mine.name = value;
        else if (key == "enemy_team_id") t.enemy.id = number;
        else if (key == "enemy_team_tag") t.enemy.tag = value;
        else if (key == "enemy_team_flag") t.enemy.flag = value;
        else if (key == "enemy_team_name") t.enemy.name = value;
        else if (key == "hub_ip") t.hubIp = value;
        else if (key == "team")
        {
            // team <id> <tag> <flag> <name>
            std::istringstream words{ value };
            TestTeam team{};
            if (words >> team.id >> team.tag >> team.flag && std::getline(words >> std::ws, team.name))
            {
                t.others.push_back(team);
            }
        }
    }

    return true;
}

// tournament.txt, plus one file per event in csgo_gc/events with its teams
static TestTournament LoadTestTournament()
{
    TestTournament t;
    t.enabled = ReadTournamentFile("csgo_gc/tournament.txt", t);

    std::map<int, std::filesystem::path> files; // by event id
    std::error_code error; // no events folder is fine
    for (const auto &entry : std::filesystem::directory_iterator{ "csgo_gc/events", error })
    {
        TestTournament event;
        event.eventId = 0;
        if (entry.path().extension() == ".txt" && ReadTournamentFile(entry.path(), event) && event.eventId > 0)
        {
            files[event.eventId] = entry.path();
            t.events.push_back({ event.eventId, event.eventTag, event.eventName });
            t.raw += event.raw;
        }
    }

    // the event_* one from tournament.txt, if it has no file of its own
    if (!files.contains(t.eventId))
    {
        t.events.push_back({ t.eventId, t.eventTag, t.eventName });
    }
    std::sort(t.events.begin(), t.events.end(),
        [](const TestEvent &a, const TestEvent &b) { return a.id < b.id; });

    // my_event.txt holds the event picked in the menu, it wins over event_*
    std::ifstream pickedEvent{ "csgo_gc/my_event.txt" };
    int eventId = 0;
    if (pickedEvent >> eventId)
    {
        for (const TestEvent &event : t.events)
        {
            if (event.id == eventId)
            {
                t.eventId = event.id;
                t.eventTag = event.tag;
                t.eventName = event.name;
                t.raw += std::format("my_event {}\n", eventId);
                break;
            }
        }
    }

    // the teams on offer: the event file's, else the ones in tournament.txt
    std::vector<TestTeam> roster{ t.mine, t.enemy };
    roster.insert(roster.end(), t.others.begin(), t.others.end());
    if (const auto found = files.find(t.eventId); found != files.end())
    {
        t.others.clear();
        ReadTournamentFile(found->second, t);
        if (!t.others.empty())
        {
            roster = t.others;
        }
    }

    auto find = [&roster](int id)
    {
        return std::find_if(roster.begin(), roster.end(), [id](const TestTeam &team) { return team.id == id; });
    };

    // own team: picked in the menu, else my_team_*, else the first that played
    std::ifstream pickedTeam{ "csgo_gc/my_team.txt" };
    int teamId = 0;
    pickedTeam >> teamId;
    auto mine = find(teamId);
    if (mine == roster.end()) mine = find(t.mine.id);
    if (mine == roster.end()) mine = roster.begin();
    t.mine = *mine;

    auto enemy = t.enemy.id == t.mine.id ? roster.end() : find(t.enemy.id);
    if (enemy == roster.end())
    {
        enemy = std::find_if(roster.begin(), roster.end(),
            [&t](const TestTeam &team) { return team.id != t.mine.id; });
    }
    if (enemy != roster.end()) t.enemy = *enemy;

    t.others = roster;
    t.raw += std::format("my_team {}\n", t.mine.id);
    return t;
}

// the client matches the lobby selection by these names, ids alone aren't enough
static void FillEvent(TournamentEvent &event, const TestTournament &t)
{
    event.set_event_id(t.eventId);
    event.set_event_tag(t.eventTag);
    event.set_event_name(t.eventName);
    event.set_event_public(1);
    event.set_event_stage_id(t.stageId);
    event.set_event_stage_name(t.stageName);
}

static void FillTeam(TournamentTeam &team, const TestTeam &source, uint32_t accountId)
{
    team.set_team_id(source.id);
    team.set_team_tag(source.tag);
    team.set_team_flag(source.flag);
    team.set_team_name(source.name);
    TournamentPlayer *player = team.add_players();
    player->set_account_id(accountId);
    player->set_player_nick("player");
}

ClientGC::ClientGC(uint64_t steamId)
    : m_steamId{ steamId }
    , m_inventory{ steamId }
{
    // also called from ServerGC's constructor
    Graffiti::Initialize();

    StartThread();

    Platform::Print("ClientGC spawned for user {}\n", steamId);
    Platform::Print("TEST: build 16 (event files)\n");

}

ClientGC::~ClientGC()
{
    StopThread();
    Platform::Print("ClientGC destroyed\n");
}

void ClientGC::HandleEvent(GCEvent type, uint64_t id, std::vector<uint8_t> &&buffer)
{
    switch (type)
    {
    case GCEvent::Message:
        HandleMessage(static_cast<uint32_t>(id), buffer.data(), static_cast<uint32_t>(buffer.size()));
        break;

    case GCEvent::NetMessage:
        HandleNetMessage(id, buffer.data(), static_cast<uint32_t>(buffer.size()));
        break;

    case GCEvent::SetAuthTicket:
        SetAuthTicket(static_cast<uint32_t>(id), std::move(buffer));
        break;

    case GCEvent::ClearAuthTicket:
        ClearAuthTicket(static_cast<uint32_t>(id));
        break;

    case GCEvent::Tick:
    {
        InventoryUpdate();

        static TestTournament test;
        static time_t nextLoad;
        if (s_stopSearchAt && time(nullptr) >= s_stopSearchAt)
        {
            CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
            update.set_matchmaking(0);
            SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);
            s_stopSearchAt = 0;
            nextLoad = 0; // show the new team now
        }
        if (time(nullptr) >= nextLoad)
        {
            test = LoadTestTournament();
            nextLoad = time(nullptr) + 5;
        }
        if (!test.enabled)
        {
            break;
        }

        const std::string hello = std::format("HELLO {} {}", AccountId(), test.mine.id);
        Hub::Connect(test.hubIp, hello);

        // tournament.txt was edited: update the menu, and tell the hub our team
        static std::string shown;
        if (test.raw != shown)
        {
            if (!shown.empty())
            {
                OnMatchmakingHello();
                Hub::Send(hello);
                Platform::Print("TEST: settings changed, menu updated\n");
            }
            shown = test.raw;
        }

        for (const std::string &line : Hub::Poll())
        {
            std::istringstream words{ line };
            std::string command;
            words >> command;

            if (command == "DRAFT")
            {
                int teamA = 0, teamB = 0, stage = 0, mapCount = 0;
                words >> teamA >> teamB >> stage >> mapCount;

                CDataGCCStrike15_v2_TournamentMatchDraft draft;
                draft.set_event_id(test.eventId);
                draft.set_event_stage_id(stage);
                draft.set_team_id_0(teamA);
                draft.set_team_id_1(teamB);
                draft.set_maps_count(mapCount);
                draft.set_maps_current(0);
                draft.set_team_id_start(teamA);
                draft.set_team_id_veto1(teamA);
                draft.set_team_id_pickn(teamA);
                int mapId = 0, ct = 0;
                while (words >> mapId >> ct)
                {
                    auto *entry = draft.add_drafts();
                    entry->set_mapid(mapId);
                    entry->set_team_id_ct(ct);
                }
                SendMessageToGame(false, k_EMsgGCCStrike15_v2_DraftSummary, draft);
            }
            else if (command == "MATCH")
            {
                std::string details;
                std::getline(words, details);

                CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve reserve;
                FillReserve(reserve, test.hubIp, details, AccountId());

                SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve, reserve);
                Platform::Print("TEST: match offered, reservation {} map {} server {}\n",
                    reserve.reservationid(), reserve.map(), reserve.server_address());
            }
            else if (command == "ONGOING")
            {
                // reported in the matchmaking hello, which gives the menu its reconnect button
                std::string details;
                std::getline(words, details);
                if (details != s_ongoingMatch)
                {
                    s_ongoingMatch = details;
                    Platform::Print("TEST: ongoing match (reservation port map gametype):{}\n", details);
                    OnMatchmakingHello();
                }
            }
            else if (command == "ENDED")
            {
                if (!s_ongoingMatch.empty())
                {
                    s_ongoingMatch.clear();
                    OnMatchmakingHello();
                }
            }
            else if (command == "CANCEL")
            {
                CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
                update.set_matchmaking(0);
                SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);
            }
        }
    }
        break;

    default:
        assert(false);
        break;
    }
}

void ClientGC::HandleMessage(uint32_t type, const void *data, uint32_t size)
{
    GCMessageRead messageRead{ type, data, size };
    if (!messageRead.IsValid())
    {
        assert(false);
        return;
    }

    if (messageRead.IsProtobuf())
    {
        const TestTournament test = LoadTestTournament();
        const std::string hello = std::format("HELLO {} {}", AccountId(), test.mine.id);

        // log raw bytes of every message, including the ones handled below
        if (test.enabled)
        {
            std::string hex;
            for (uint32_t i = 0; i < size && i < 256; i++)
            {
                hex += std::format("{:02x}", static_cast<const uint8_t *>(data)[i]);
            }
            Platform::Print("TEST: received {} size={} {}\n", MessageName(messageRead.TypeUnmasked()), size, hex);
        }

        if (test.enabled && messageRead.TypeUnmasked() == k_EMsgGCCStrike15_v2_MatchmakingStart)
        {
            CMsgGCCStrike15_v2_MatchmakingStart start;
            if (!messageRead.ReadProtobuf(start))
            {
                Platform::Print("TEST: could not parse MatchmakingStart\n");
                return;
            }

            const TournamentMatchSetup &setup = start.tournament_match();
            int enemy = setup.team_id_ct() == test.mine.id ? setup.team_id_t() : setup.team_id_ct();

            CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
            update.set_matchmaking(1);
            SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);

            // not a real search: a team or event switch, or your own team as opponent
            if (setup.event_stage_id() >= PlayAsStageId || enemy == test.mine.id)
            {
                if (setup.event_stage_id() > PlayAsStageId)
                {
                    std::ofstream{ "csgo_gc/my_event.txt" } << setup.event_stage_id() - PlayAsStageId;
                }
                if (setup.event_stage_id() == PlayAsStageId)
                {
                    std::ofstream{ "csgo_gc/my_team.txt" } << enemy;
                }
                // give the lobby time to start searching before stopping it
                s_stopSearchAt = time(nullptr) + 2;
                return;
            }

            Hub::Connect(test.hubIp, hello);
            Hub::Send(std::format("QUEUE {} {} {} {}", test.mine.id, enemy, start.game_type(), setup.event_stage_id()));
            return;
        }

        // the client uploads each choice as an edited copy of the draft
        if (test.enabled && messageRead.TypeUnmasked() == k_EMsgGCCStrike15_v2_DraftSummary)
        {
            CDataGCCStrike15_v2_TournamentMatchDraft draft;
            if (!messageRead.ReadProtobuf(draft))
            {
                Platform::Print("TEST: could not parse DraftSummary\n");
                return;
            }

            std::string line = "PICK";
            for (const auto &entry : draft.drafts())
            {
                line += std::format(" {} {}", entry.mapid(), entry.team_id_ct());
            }
            Hub::Send(line);
            return;
        }

        if (test.enabled && messageRead.TypeUnmasked() == k_EMsgGCCStrike15_v2_MatchmakingStop)
        {
            CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
            update.set_matchmaking(0);
            SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);

            CMsgGCCStrike15_v2_MatchmakingStop stop;
            if (messageRead.ReadProtobuf(stop) && !s_ongoingMatch.empty())
            {
                if (stop.abandon())
                {
                    s_ongoingMatch.clear();
                }
                // a failed reconnect also ends up here, so give the game the match again
                OnMatchmakingHello();
                Platform::Print("TEST: hello resent, ongoing match:{}\n", s_ongoingMatch);
            }
            Hub::Send("CANCEL");
            return;
        }

        switch (messageRead.TypeUnmasked())
        {
        case k_EMsgGCClientHello:
        case k_EMsgGCClientHelloPW:
        case k_EMsgGCClientHelloR2:
        case k_EMsgGCClientHelloR3:
        case k_EMsgGCClientHelloR4:
        case k_EMsgGCClientHelloPartner:
            OnClientHello(messageRead);
            break;

        case k_EMsgGCCStrike15_v2_MatchmakingClient2GCHello:
            OnMatchmakingHello();
            break;

        case k_EMsgGCRequestInventoryRefresh:
            OnRequestInventoryRefresh();
            break;

        case k_EMsgGCAdjustItemEquippedState:
            AdjustItemEquippedState(messageRead);
            break;

        case k_EMsgGCCStrike15_v2_ClientPlayerDecalSign:
            ClientPlayerDecalSign(messageRead);
            break;

        case k_EMsgGCUseItemRequest:
            UseItemRequest(messageRead);
            break;

        case k_EMsgGCCStrike15_v2_ClientRequestJoinServerData:
            ClientRequestJoinServerData(messageRead);
            break;

        case k_EMsgGCSetItemPositions:
            SetItemPositions(messageRead);
            break;

        case k_EMsgGCApplySticker:
            ApplySticker(messageRead);
            break;

        case k_EMsgGCStoreGetUserData:
            StoreGetUserData(messageRead);
            break;

        case k_EMsgGCStorePurchaseInit:
            StorePurchaseInit(messageRead);
            break;

        case k_EMsgGCStorePurchaseFinalize:
            StorePurchaseFinalize(messageRead);
            break;

        case k_EMsgGCCasketItemLoadContents:
            ProcessCasketItemLoadContents(messageRead);
            break;

        case k_EMsgGCCasketItemAdd:
            ProcessCasketItemAdd(messageRead);
            break;

        case k_EMsgGCCasketItemExtract:
            ProcessCasketItemExtract(messageRead);
            break;

        case k_EMsgGCCStrike15_v2_GetEventFavorites_Request:
            OnGetEventFavorites(messageRead);
            break;

        case k_EMsgGCCStrike15_v2_Party_Register:
            OnPartyRegister(messageRead);
            break;

        default:
            Platform::Print("ClientGC::HandleMessage: unhandled protobuf message {}\n",
                MessageName(messageRead.TypeUnmasked()));
            break;
        }
    }
    else
    {
        switch (messageRead.TypeUnmasked())
        {
        case k_EMsgGCCraft:
            CraftItem(messageRead);
            break;

        case k_EMsgGCDelete:
            DeleteItem(messageRead);
            break;

        case k_EMsgGCUnlockCrate:
            UnlockCrate(messageRead);
            break;

        case k_EMsgGCNameItem:
            NameItem(messageRead);
            break;

        case k_EMsgGCNameBaseItem:
            NameBaseItem(messageRead);
            break;

        case k_EMsgGCRemoveItemName:
            RemoveItemName(messageRead);
            break;

        case k_EMsgGCStorePurchaseFinalize:
            StorePurchaseFinalizeStruct(messageRead);
            break;

        default:
            Platform::Print("ClientGC::HandleMessage: unhandled struct message {}\n",
                MessageName(messageRead.TypeUnmasked()));
            break;
        }
    }
}

void ClientGC::HandleNetMessage(uint64_t steamId, const void *data, uint32_t size)
{
    // pass 0 as type so it gets parsed from the message
    GCMessageRead messageRead{ 0, data, size };
    if (!messageRead.IsValid())
    {
        assert(false);
        return;
    }

    if (!messageRead.IsProtobuf() && messageRead.TypeUnmasked() == k_EMsgNetworkConnect)
    {
        HandleConnect(steamId, messageRead);
        return;
    }

    if (!m_serverSteamId || steamId != m_serverSteamId)
    {
        Platform::Print("ClientGC: ignored message from {} (not our gs {})\n", steamId, m_serverSteamId);
        return;
    }

    if (messageRead.IsProtobuf())
    {
        switch (messageRead.TypeUnmasked())
        {
        case k_EMsgGC_IncrementKillCountAttribute:
            IncrementKillCountAttribute(messageRead);
            return;
        }
    }

    Platform::Print("ClientGC::HandleNetMessage: unhandled protobuf message {}\n",
        MessageName(messageRead.TypeUnmasked()));
}

void ClientGC::SetAuthTicket(uint32_t handle, std::vector<uint8_t> &&buffer)
{
    AuthTicket &ticket = m_tickets[handle];
    ticket.steamId = 0;
    ticket.buffer = std::move(buffer);
}

void ClientGC::ClearAuthTicket(uint32_t handle)
{
    auto it = m_tickets.find(handle);
    if (it == m_tickets.end())
    {
        assert(false);
        Platform::Print("ClientGC: tried to clear a nonexistent auth ticket???\n");
        return;
    }

    if (it->second.steamId)
    {
        Platform::Print("ClientGC: closing p2p session with {}\n", it->second.steamId);
        PostToHost(HostEvent::CloseChannel, it->second.steamId, {});

        if (it->second.steamId == m_serverSteamId)
        {
            Platform::Print("ClientGC: clearing gs identity\n");
            m_serverSteamId = 0;

            // kind of cringe to store this in inventory...
            m_inventory.ResetGameServerCache();
        }
    }

    m_tickets.erase(it);
}

void ClientGC::HandleConnect(uint64_t steamId, GCMessageRead &message)
{
    uint32_t ticketSize = message.ReadUint32();
    const void *ticket = message.ReadData(ticketSize);
    if (!message.IsValid())
    {
        Platform::Print("ClientGC: ignored connection from {} (malformed message)\n", steamId);
        return;
    }

    for (auto &[handle, authTicket] : m_tickets)
    {
        if (authTicket.buffer.size() == ticketSize && !memcmp(authTicket.buffer.data(), ticket, ticketSize))
        {
            authTicket.steamId = steamId;
            m_serverSteamId = steamId;
            Platform::Print("ClientGC: sending socache to {}\n", steamId);
            HandleSOCacheRequest();
            return;
        }
    }

    Platform::Print("ClientGC: ignored connection from {} (ticket mismatch)\n", steamId);
}

void ClientGC::HandleSOCacheRequest()
{
    CMsgSOCacheSubscribed message;
    m_inventory.BuildCacheSubscription(message, GetConfig().m_level, true);

    GCMessageWrite messageWrite{ k_ESOMsg_CacheSubscribed, message };
    PostToHost(HostEvent::NetMessage, m_serverSteamId, std::move(messageWrite).TakeBuffer());
}

void ClientGC::InventoryUpdate()
{
    InventoryChangeMessages changeMessages;
    if (m_inventory.Update(changeMessages))
    {
        SendInventoryChangeMessages(changeMessages);
    }
}

void ClientGC::SendMessageToGame(bool server, uint32_t type, const google::protobuf::MessageLite &message, uint64_t jobId)
{
    GCMessageWrite messageWrite{ type, message, jobId };

    if (server)
    {
        if (m_serverSteamId)
        {
            PostToHost(HostEvent::NetMessage, m_serverSteamId, std::move(messageWrite).TakeBuffer());
        }
    }
    else
    {
        uint32_t typeMasked = messageWrite.TypeMasked();
        PostToHost(HostEvent::Message, typeMasked, std::move(messageWrite).TakeBuffer());
    }
}

void ClientGC::SendSOCacheMessages(const SOCacheMessages &messages, bool server)
{
    for (const CMsgSOSingleObject &destroyed : messages.destroyed)
    {
        SendMessageToGame(server, k_ESOMsg_Destroy, destroyed);
    }

    for (const CMsgSOSingleObject &created : messages.created)
    {
        SendMessageToGame(server, k_ESOMsg_Create, created);
    }

    if (messages.updated.objects_modified_size())
    {
        SendMessageToGame(server, k_ESOMsg_UpdateMultiple, messages.updated);
    }
}

void ClientGC::SendInventoryChangeMessages(const InventoryChangeMessages &result)
{
    SendSOCacheMessages(result.client, false);
    SendSOCacheMessages(result.gameServer, true);

    if (result.notification.has_request())
    {
        // never sent to the gameserver
        SendMessageToGame(false, k_EMsgGCItemCustomizationNotification, result.notification);
    }
}

constexpr uint32_t MakeAddress(uint32_t v1, uint32_t v2, uint32_t v3, uint32_t v4)
{
    return v4 | (v3 << 8) | (v2 << 16) | (v1 << 24);
}

static void BuildCSWelcome(CMsgCStrike15Welcome &message)
{
    // mikkotodo cleanup dox
    message.set_store_item_hash(136617352);
    message.set_timeplayedconsecutively(0);
    message.set_time_first_played(1329845773);
    message.set_last_time_played(1680260376);
    message.set_last_ip_address(MakeAddress(127, 0, 0, 1));
}

void ClientGC::BuildMatchmakingHello(CMsgGCCStrike15_v2_MatchmakingGC2ClientHello &message)
{
    message.set_account_id(AccountId());

    // this is the state of csgo matchmaking in 2024
    message.mutable_global_stats()->set_players_online(0);
    message.mutable_global_stats()->set_servers_online(0);
    message.mutable_global_stats()->set_players_searching(0);
    message.mutable_global_stats()->set_servers_available(0);
    message.mutable_global_stats()->set_ongoing_matches(0);
    message.mutable_global_stats()->set_search_time_avg(0);

    // don't write search_statistics

    message.mutable_global_stats()->set_main_post_url("");

    // bullshit
    message.mutable_global_stats()->set_required_appid_version(13857);
    message.mutable_global_stats()->set_pricesheet_version(1680057676); // mikkotodo revisit
    message.mutable_global_stats()->set_twitch_streams_version(2);

    // NOTE: on 2013 this is actually game_monthly_uniques!!! probably not read there so keep the event id
    message.mutable_global_stats()->set_active_tournament_eventid(20);

    message.mutable_global_stats()->set_active_survey_id(0);
    message.mutable_global_stats()->set_required_appid_version2(13862); // csgo s2

    message.set_vac_banned(GetConfig().m_vacBanned);

    // set competitive rank and wins here for old builds
    message.mutable_ranking()->set_account_id(AccountId());
    message.mutable_ranking()->set_rank_id(GetConfig().m_competitiveRank);
    message.mutable_ranking()->set_wins(GetConfig().m_competitiveWins);

    message.mutable_commendation()->set_cmd_friendly(GetConfig().m_commendedFriendly);
    message.mutable_commendation()->set_cmd_teaching(GetConfig().m_commendedTeaching);
    message.mutable_commendation()->set_cmd_leader(GetConfig().m_commendedLeader);
    message.set_player_level(GetConfig().m_level);
    message.set_player_cur_xp(GetConfig().m_xp);

    const TestTournament test = LoadTestTournament();
    if (test.enabled)
    {
        message.mutable_global_stats()->set_active_tournament_eventid(test.eventId);
        // the upstream values are newer than this build and trigger "client needs to update"
        message.mutable_global_stats()->set_required_appid_version(0);
        message.mutable_global_stats()->set_required_appid_version2(0);
        FillEvent(*message.mutable_my_current_event(), test);
        FillEvent(*message.add_my_current_event_stages(), test);
        TournamentEvent *stage2 = message.add_my_current_event_stages();
        FillEvent(*stage2, test);
        stage2->set_event_stage_id(test.stage2Id);
        stage2->set_event_stage_name(test.stage2Name);
        TournamentEvent *playAs = message.add_my_current_event_stages();
        FillEvent(*playAs, test);
        playAs->set_event_stage_id(PlayAsStageId);
        playAs->set_event_stage_name("Play as picked team");
        for (const TestEvent &other : test.events)
        {
            if (other.id != test.eventId)
            {
                TournamentEvent *entry = message.add_my_current_event_stages();
                FillEvent(*entry, test);
                entry->set_event_stage_id(PlayAsStageId + other.id);
                entry->set_event_stage_name("Event: " + other.name);
            }
        }
        FillTeam(*message.mutable_my_current_team(), test.mine, AccountId());
        FillTeam(*message.add_my_current_event_teams(), test.mine, AccountId());
        FillTeam(*message.add_my_current_event_teams(), test.enemy, 1);

        std::vector<int> added{ test.mine.id, test.enemy.id };
        uint32_t standIn = 2; // made up account, one per team
        for (const TestTeam &team : test.others)
        {
            if (std::find(added.begin(), added.end(), team.id) == added.end())
            {
                FillTeam(*message.add_my_current_event_teams(), team, standIn++);
                added.push_back(team.id);
            }
        }
        if (!s_ongoingMatch.empty())
        {
            FillReserve(*message.mutable_ongoingmatch(), test.hubIp, s_ongoingMatch, AccountId());
        }
    }
}

void ClientGC::BuildClientWelcome(CMsgClientWelcome &message, const CMsgCStrike15Welcome &csWelcome,
    const CMsgGCCStrike15_v2_MatchmakingGC2ClientHello &matchmakingHello)
{
    message.set_version(0); // this is accurate
    message.set_game_data(csWelcome.SerializeAsString());
    m_inventory.BuildCacheSubscription(*message.add_outofdate_subscribed_caches(), GetConfig().m_level, false);
    message.mutable_location()->set_latitude(65.0133006f);
    message.mutable_location()->set_longitude(25.4646212f);
    message.mutable_location()->set_country(GetConfig().m_country);
    message.set_game_data2(matchmakingHello.SerializeAsString());
    message.set_rtime32_gc_welcome_timestamp(static_cast<uint32_t>(time(nullptr)));
    message.set_currency(GetConfig().m_currency);
    message.set_txn_country_code(GetConfig().m_country);
}

void ClientGC::SendRankUpdate()
{
    CMsgGCCStrike15_v2_ClientGCRankUpdate message;

    PlayerRankingInfo *rank = message.add_rankings();
    rank->set_account_id(AccountId());
    rank->set_rank_id(GetConfig().m_competitiveRank);
    rank->set_wins(GetConfig().m_competitiveWins);
    rank->set_rank_type_id(RankTypeCompetitive);

    rank = message.add_rankings();
    rank->set_account_id(AccountId());
    rank->set_rank_id(GetConfig().m_wingmanRank);
    rank->set_wins(GetConfig().m_wingmanWins);
    rank->set_rank_type_id(RankTypeWingman);

    rank = message.add_rankings();
    rank->set_account_id(AccountId());
    rank->set_rank_id(GetConfig().m_dangerZoneRank);
    rank->set_wins(GetConfig().m_dangerZoneWins);
    rank->set_rank_type_id(RankTypeDangerZone);

    SendMessageToGame(false, k_EMsgGCCStrike15_v2_ClientGCRankUpdate, message);
}

void ClientGC::OnClientHello(GCMessageRead &messageRead)
{
    CMsgClientHello hello;
    if (!messageRead.ReadProtobuf(hello))
    {
        Platform::Print("Parsing CMsgClientHello failed, ignoring\n");
        return;
    }

    // we don't care about anything in this message, just reply
    CMsgCStrike15Welcome csWelcome;
    BuildCSWelcome(csWelcome);

    CMsgGCCStrike15_v2_MatchmakingGC2ClientHello mmHello;
    BuildMatchmakingHello(mmHello);

    CMsgClientWelcome clientWelcome;
    BuildClientWelcome(clientWelcome, csWelcome, mmHello);

    SendMessageToGame(false, k_EMsgGCClientWelcome, clientWelcome);

    // the real gc sends this a bit later when it has more info to put on it
    // however we have everything at our fingertips so send it right away
    // mikkotodo is this even needed? k_EMsgGCClientWelcome should have it all already
    SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello, mmHello);

    // send all ranks here as well, it's a bit back and forth with real gc
    SendRankUpdate();
}

void ClientGC::OnMatchmakingHello()
{
    // only old builds explicitly request for this
    CMsgGCCStrike15_v2_MatchmakingGC2ClientHello mmHello;
    BuildMatchmakingHello(mmHello);
    SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello, mmHello);
}

void ClientGC::OnRequestInventoryRefresh()
{
    // only pre dota gcsdk merge builds send this
    m_inventory.SetOldProtocol(true);

    CMsgSOCacheSubscribed message;
    m_inventory.BuildCacheSubscription(message, GetConfig().m_level, false);
    SendMessageToGame(false, k_ESOMsg_CacheSubscribed, message);
}

void ClientGC::AdjustItemEquippedState(GCMessageRead &messageRead)
{
    CMsgAdjustItemEquippedState message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgAdjustItemEquippedState failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.EquipItem(message.item_id(), message.new_class(), message.new_slot());
    SendInventoryChangeMessages(messages);
}

void ClientGC::ClientPlayerDecalSign(GCMessageRead &messageRead)
{
    CMsgGCCStrike15_v2_ClientPlayerDecalSign message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgGCCStrike15_v2_ClientPlayerDecalSign failed, ignoring\n");
        return;
    }

    if (!Graffiti::SignMessage(*message.mutable_data()))
    {
        Platform::Print("Could not sign graffiti! it won't appear\n");
        return;
    }

    SendMessageToGame(false, k_EMsgGCCStrike15_v2_ClientPlayerDecalSign, message);
}

void ClientGC::UseItemRequest(GCMessageRead &messageRead)
{
    CMsgUseItem message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgUseItem failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.UseItem(message.item_id());
    SendInventoryChangeMessages(messages);
}

static void AddressString(uint32_t ip, uint32_t port, char *buffer, size_t bufferSize)
{
    snprintf(buffer, bufferSize,
        "%u.%u.%u.%u:%u\n",
        (ip >> 24) & 0xff,
        (ip >> 16) & 0xff,
        (ip >> 8) & 0xff,
        ip & 0xff,
        port);
}

void ClientGC::ClientRequestJoinServerData(GCMessageRead &messageRead)
{
    CMsgGCCStrike15_v2_ClientRequestJoinServerData request;
    if (!messageRead.ReadProtobuf(request))
    {
        Platform::Print("Parsing CMsgGCCStrike15_v2_ClientRequestJoinServerData failed, ignoring\n");
        return;
    }

    CMsgGCCStrike15_v2_ClientRequestJoinServerData response = request;
    response.mutable_res()->set_serverid(request.version());
    response.mutable_res()->set_direct_udp_ip(request.server_ip());
    response.mutable_res()->set_direct_udp_port(request.server_port());
    response.mutable_res()->set_reservationid(GameServerCookieId);

    char addressString[32];
    AddressString(request.server_ip(), request.server_port(), addressString, sizeof(addressString));
    response.mutable_res()->set_server_address(addressString);

    SendMessageToGame(false, k_EMsgGCCStrike15_v2_ClientRequestJoinServerData, response);
}

void ClientGC::SetItemPositions(GCMessageRead &messageRead)
{
    CMsgSetItemPositions message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgSetItemPositions failed, ignoring\n");
        return;
    }

    std::vector<CMsgItemAcknowledged> acknowledgements;
    acknowledgements.reserve(message.item_positions_size());

    InventoryChangeMessages messages = m_inventory.SetItemPositions(message, acknowledgements);

    // send these to the server only
    if (m_serverSteamId)
    {
        for (const CMsgItemAcknowledged &acknowledgement : acknowledgements)
        {
            {
                GCMessageWrite messageWrite{ k_EMsgGCItemAcknowledged, acknowledgement };
                PostToHost(HostEvent::NetMessage, m_serverSteamId, std::move(messageWrite).TakeBuffer());
            }

            // support for older builds...
            {
                CMsgItemAcknowledged__DEPRECATED deprecated;
                deprecated.set_account_id(acknowledgement.iteminfo().accountid());
                deprecated.set_inventory(acknowledgement.iteminfo().inventory());
                deprecated.set_def_index(acknowledgement.iteminfo().defindex());
                deprecated.set_quality(acknowledgement.iteminfo().quality());
                deprecated.set_rarity(acknowledgement.iteminfo().rarity());
                deprecated.set_origin(acknowledgement.iteminfo().origin());
                deprecated.set_item_id(acknowledgement.iteminfo().itemid());

                GCMessageWrite messageWrite{ k_EMsgGCItemAcknowledged__DEPRECATED, deprecated };
                PostToHost(HostEvent::NetMessage, m_serverSteamId, std::move(messageWrite).TakeBuffer());
            }
        }
    }

    SendInventoryChangeMessages(messages);
}

void ClientGC::IncrementKillCountAttribute(GCMessageRead &messageRead)
{
    CMsgIncrementKillCountAttribute message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgIncrementKillCountAttribute failed, ignoring\n");
        return;
    }

    assert(message.event_type() == 0);

    InventoryChangeMessages messages = m_inventory.IncrementKillCountAttribute(message.item_id(), message.amount());
    SendInventoryChangeMessages(messages);
}

void ClientGC::ApplySticker(GCMessageRead &messageRead)
{
    CMsgApplySticker message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgApplySticker failed, ignoring\n");
        return;
    }

    assert(!message.item_item_id() != !message.baseitem_defidx());

    InventoryChangeMessages messages;
    if (!message.sticker_item_id())
    {
        // scrape
        messages = m_inventory.ScrapeSticker(message);
    }
    else
    {
        messages = m_inventory.ApplySticker(message);
    }

    SendInventoryChangeMessages(messages);
}

void ClientGC::StoreGetUserData(GCMessageRead &messageRead)
{
    CMsgStoreGetUserData message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgStoreGetUserData failed, ignoring\n");
        return;
    }

    KeyValueRead priceSheetRead{ "csgo_gc/price_sheet.txt" };
    if (!priceSheetRead.Good())
    {
        return;
    }

    std::string binaryString;
    binaryString.reserve(1 << 17);
    priceSheetRead.Root().BinaryWriteToString(binaryString);

    // fuck you idiot
    CMsgStoreGetUserDataResponse response;
    response.set_result(1);
    response.set_currency_deprecated(GetConfig().m_currency); // for old builds
    response.set_country_deprecated(GetConfig().m_country); // for old builds
    response.set_price_sheet_version(1729); // what
    *response.mutable_price_sheet() = std::move(binaryString);

    SendMessageToGame(false, k_EMsgGCStoreGetUserDataResponse, response, messageRead.JobId());
}

void ClientGC::StorePurchaseInit(GCMessageRead &messageRead)
{
    CMsgGCStorePurchaseInit message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgGCStorePurchaseInit failed, ignoring\n");
        return;
    }

    // value doesn't matter
    assert(!m_transactionId);
    m_transactionId = Random::Uint32(1, UINT32_MAX);

    std::vector<uint32_t> purchasedDefIndexes;

    for (const auto &item : message.line_items())
    {
        for (uint32_t i = 0; i < item.quantity(); i++)
        {
            purchasedDefIndexes.push_back(item.item_def_id());
        }
    }

    InventoryChangeMessages messages = m_inventory.PurchaseItems(purchasedDefIndexes, m_transactionItemIds);

    char url[128]; // url doesn't matter, but it needs to be set
    snprintf(url, sizeof(url), "https://checkout.steampowered.com/checkout/approvetxn/%llu/?returnurl=steam", m_transactionId);

    CMsgGCStorePurchaseInitResponse response;
    response.set_result(1); // success
    response.set_txn_id(m_transactionId);
    response.set_url(url);
    response.mutable_item_ids()->Assign(m_transactionItemIds.begin(), m_transactionItemIds.end());

    SendMessageToGame(false, k_EMsgGCStorePurchaseInitResponse, response, messageRead.JobId());

    SendInventoryChangeMessages(messages);

    // this will run the steam callback
    PostToHost(HostEvent::MicroTransactionResponse, 0, {});
}

void ClientGC::StorePurchaseFinalize(GCMessageRead &messageRead)
{
    CMsgGCStorePurchaseFinalize message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgGCStorePurchaseFinalize failed, ignoring\n");
        return;
    }

    assert(m_transactionId);

    CMsgGCStorePurchaseFinalizeResponse response;
    response.set_result(1); // success
    response.mutable_item_ids()->Assign(m_transactionItemIds.begin(), m_transactionItemIds.end());
    SendMessageToGame(false, k_EMsgGCStorePurchaseFinalizeResponse, response, messageRead.JobId());

    // done with this one
    m_transactionId = 0;
}

void ClientGC::StorePurchaseFinalizeStruct(GCMessageRead &messageRead)
{
    messageRead.ReadUint64();
    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCStorePurchaseFinalize (struct) failed, ignoring\n");
        return;
    }

    assert(m_transactionId);

    {
        GCMessageWrite response{ k_EMsgGCStorePurchaseFinalizeResponse, messageRead.JobId() };

        response.WriteUint16(1); // success
        response.WriteUint32(static_cast<uint32_t>(m_transactionItemIds.size()));

        for (uint64_t id : m_transactionItemIds)
        {
            response.WriteUint64(id);
        }

        uint32_t typeMasked = response.TypeMasked();
        PostToHost(HostEvent::Message, typeMasked, std::move(response).TakeBuffer());
    }

    // done with this one
    m_transactionId = 0;
}

void ClientGC::OnGetEventFavorites(GCMessageRead &messageRead)
{
    CMsgGCCStrike15_v2_GetEventFavorites_Request request;
    if (!messageRead.ReadProtobuf(request))
    {
        Platform::Print("Parsing GetEventFavorites failed, ignoring\n");
        return;
    }

    CMsgGCCStrike15_v2_GetEventFavorites_Response response;
    response.set_all_events(request.all_events());
    response.set_json_favorites("[]");
    response.set_json_featured("[]");

    SendMessageToGame(false, k_EMsgGCCStrike15_v2_GetEventFavorites_Response, response);
}

void ClientGC::OnPartyRegister(GCMessageRead &messageRead)
{
    CMsgGCCStrike15_v2_Party_Register message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Failed to parse Party_Register\n");
        return;
    }

    uint32_t lobbyId = message.id();
    if (!lobbyId)
    {
        lobbyId = Random::Uint32(1, UINT32_MAX);
    }

    CMsgGCCStrike15_v2_Party_Register response;
    response.set_id(lobbyId);
    response.set_ver(message.ver());
    response.set_apr(1);
    response.set_ark(static_cast<uint32_t>(GetConfig().m_competitiveRank) * 10);
    response.set_grp(3);
    response.set_slots(5);
    response.set_launcher(message.launcher());
    response.set_game_type(message.game_type());

    SendMessageToGame(false, k_EMsgGCCStrike15_v2_Party_Register, response);
}

void ClientGC::CraftItem(GCMessageRead &messageRead)
{
    /*uint16_t recipeDefIndex =*/messageRead.ReadUint16();
    uint16_t itemIdCount = messageRead.ReadUint16();
    const void *itemIdsPtr = messageRead.ReadData(itemIdCount * sizeof(uint64_t));
    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCCraft failed, ignoring\n");
        return;
    }

    auto itemIds = std::make_unique_for_overwrite<uint64_t[]>(itemIdCount);
    memcpy(itemIds.get(), itemIdsPtr, itemIdCount * sizeof(uint64_t));

    uint64_t outputItemId;
    InventoryChangeMessages messages = m_inventory.CraftItem({ itemIds.get(), itemIdCount }, outputItemId);
    SendInventoryChangeMessages(messages);

    {
        GCMessageWrite craftResponse{ k_EMsgGCCraftResponse };
        craftResponse.WriteUint32(0); // wtf
        craftResponse.WriteUint16(0); // wtf
        craftResponse.WriteUint16(1); // item count
        craftResponse.WriteUint64(outputItemId);

        uint32_t typeMasked = craftResponse.TypeMasked();
        PostToHost(HostEvent::Message, typeMasked, std::move(craftResponse).TakeBuffer());
    }
}

void ClientGC::DeleteItem(GCMessageRead &messageRead)
{
    // there is data after this, but i don't know what it is
    uint64_t itemId = messageRead.ReadUint64();
    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCDelete failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.RemoveItem(itemId);
    SendInventoryChangeMessages(messages);
}

void ClientGC::UnlockCrate(GCMessageRead &messageRead)
{
    uint64_t keyId = messageRead.ReadUint64();
    uint64_t crateId = messageRead.ReadUint64();
    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCUnlockCrate failed, ignoring\n");
        return;
    }

    Platform::Print("CASE OPENING {} with {}\n", crateId, keyId);

    InventoryChangeMessages messages = m_inventory.UnlockCrate(crateId, keyId);
    SendInventoryChangeMessages(messages);

    // send this for old builds
    // FIXME: payload contents? don't think game reads it so we
    // can just pass an empty protobuf though... should probably
    // have a more idiomatic way of sending empty messages
    CMsgRequestInventoryRefresh response;
    SendMessageToGame(false, k_EMsgGCUnlockCrateResponse, response);
}

void ClientGC::NameItem(GCMessageRead &messageRead)
{
    uint64_t nameTagId = messageRead.ReadUint64();
    uint64_t itemId = messageRead.ReadUint64();
    messageRead.ReadData(1); // skip the sentinel
    std::string_view name = messageRead.ReadString();

    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCNameItem failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.NameItem(nameTagId, itemId, name);
    SendInventoryChangeMessages(messages);
}

void ClientGC::NameBaseItem(GCMessageRead &messageRead)
{
    uint64_t nameTagId = messageRead.ReadUint64();
    uint32_t defIndex = messageRead.ReadUint32();
    messageRead.ReadData(1); // skip the sentinel
    std::string_view name = messageRead.ReadString();

    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCNameBaseItem failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.NameBaseItem(nameTagId, defIndex, name);
    SendInventoryChangeMessages(messages);
}

void ClientGC::RemoveItemName(GCMessageRead &messageRead)
{
    uint64_t itemId = messageRead.ReadUint64();
    if (!messageRead.IsValid())
    {
        Platform::Print("Parsing CMsgGCRemoveItemName failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.RemoveItemName(itemId);
    SendInventoryChangeMessages(messages);
}

void ClientGC::ProcessCasketItemLoadContents(GCMessageRead &messageRead)
{
    CMsgCasketItem message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgCasketItem failed, ignoring\n");
        return;
    }

    InventoryChangeMessages contents = m_inventory.LoadCasketContents(message.casket_item_id());
    SendInventoryChangeMessages(contents);

    CMsgGCItemCustomizationNotification notification;
    notification.set_request(k_EGCItemCustomizationNotification_CasketContents);
    notification.add_item_id(message.casket_item_id());
    SendMessageToGame(false, k_EMsgGCItemCustomizationNotification, notification);
}

void ClientGC::ProcessCasketItemAdd(GCMessageRead &messageRead)
{
    CMsgCasketItem message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgCasketItem failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.CasketItemAdd(message.casket_item_id(), message.item_item_id());
    SendInventoryChangeMessages(messages);
}

void ClientGC::ProcessCasketItemExtract(GCMessageRead &messageRead)
{
    CMsgCasketItem message;
    if (!messageRead.ReadProtobuf(message))
    {
        Platform::Print("Parsing CMsgCasketItem failed, ignoring\n");
        return;
    }

    InventoryChangeMessages messages = m_inventory.CasketItemExtract(message.casket_item_id(), message.item_item_id());
    SendInventoryChangeMessages(messages);
}

// also used by gc_server.cpp

const char *MessageName(uint32_t type)
{
    switch (type)
    {
#define HANDLE_MSG(e) \
    case e: \
        return #e
        HANDLE_MSG(k_EMsgGCSystemMessage); // 4001;
        HANDLE_MSG(k_EMsgGCReplicateConVars); // 4002;
        HANDLE_MSG(k_EMsgGCConVarUpdated); // 4003;
        HANDLE_MSG(k_EMsgGCInQueue); // 4008;
        HANDLE_MSG(k_EMsgGCInviteToParty); // 4501;
        HANDLE_MSG(k_EMsgGCInvitationCreated); // 4502;
        HANDLE_MSG(k_EMsgGCPartyInviteResponse); // 4503;
        HANDLE_MSG(k_EMsgGCKickFromParty); // 4504;
        HANDLE_MSG(k_EMsgGCLeaveParty); // 4505;
        HANDLE_MSG(k_EMsgGCServerAvailable); // 4506;
        HANDLE_MSG(k_EMsgGCClientConnectToServer); // 4507;
        HANDLE_MSG(k_EMsgGCGameServerInfo); // 4508;
        HANDLE_MSG(k_EMsgGCError); // 4509;
        HANDLE_MSG(k_EMsgGCReplay_UploadedToYouTube); // 4510;
        HANDLE_MSG(k_EMsgGCLANServerAvailable); // 4511;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Base); // 9100;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingStart); // 9101;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingStop); // 9102;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingClient2ServerPing); // 9103;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate); // 9104;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingServerReservationResponse); // 9106;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve); // 9107;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingClient2GCHello); // 9109;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello); // 9110;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingGC2ClientAbandon); // 9112;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchmakingOperator2GCBlogUpdate); // 9117;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ServerNotificationForUserPenalty); // 9118;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientReportPlayer); // 9119;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientReportServer); // 9120;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientCommendPlayer); // 9121;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientReportResponse); // 9122;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientCommendPlayerQuery); // 9123;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientCommendPlayerQueryResponse); // 9124;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_WatchInfoUsers); // 9126;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestPlayersProfile); // 9127;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_PlayersProfile); // 9128;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_PlayerOverwatchCaseUpdate); // 9131;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_PlayerOverwatchCaseAssignment); // 9132;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_PlayerOverwatchCaseStatus); // 9133;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientTextMsg); // 9134;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Client2GCTextMsg); // 9135;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchEndRunRewardDrops); // 9136;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchEndRewardDropsNotification); // 9137;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestWatchInfoFriends2); // 9138;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchList); // 9139;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListRequestCurrentLiveGames); // 9140;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListRequestRecentUserGames); // 9141;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ServerReservationUpdate); // 9142;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientVarValueNotificationInfo); // 9144;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListRequestTournamentGames); // 9146;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListRequestFullGameInfo); // 9147;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GiftsLeaderboardRequest); // 9148;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GiftsLeaderboardResponse); // 9149;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ServerVarValueNotificationInfo); // 9150;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientSubmitSurveyVote); // 9152;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Server2GCClientValidate); // 9153;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListRequestLiveGameForUser); // 9154;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Client2GCEconPreviewDataBlockRequest); // 9156;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Client2GCEconPreviewDataBlockResponse); // 9157;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_AccountPrivacySettings); // 9158;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_SetMyActivityInfo); // 9159;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListRequestTournamentPredictions); // 9160;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListUploadTournamentPredictions); // 9161;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_DraftSummary); // 9162;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestJoinFriendData); // 9163;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestJoinServerData); // 9164;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestNewMission); // 9165;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientTournamentInfo); // 9167;
        HANDLE_MSG(k_EMsgGC_GlobalGame_Subscribe); // 9168;
        HANDLE_MSG(k_EMsgGC_GlobalGame_Unsubscribe); // 9169;
        HANDLE_MSG(k_EMsgGC_GlobalGame_Play); // 9170;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_AcknowledgePenalty); // 9171;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin); // 9172;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientGlobalStats); // 9173;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Client2GCStreamUnlock); // 9174;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_FantasyRequestClientData); // 9175;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_FantasyUpdateClientData); // 9176;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GCToClientSteamdatagramTicket); // 9177;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientToGCRequestTicket); // 9178;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientToGCRequestElevate); // 9179;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GlobalChat); // 9180;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GlobalChat_Subscribe); // 9181;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GlobalChat_Unsubscribe); // 9182;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientAuthKeyCode); // 9183;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GotvSyncPacket); // 9184;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientPlayerDecalSign); // 9185;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientLogonFatalError); // 9187;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientPollState); // 9188;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Party_Register); // 9189;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Party_Unregister); // 9190;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Party_Search); // 9191;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Party_Invite); // 9192;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_Account_RequestCoPlays); // 9193;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientGCRankUpdate); // 9194;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestOffers); // 9195;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientAccountBalance); // 9196;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientPartyJoinRelay); // 9197;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientPartyWarning); // 9198;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_SetEventFavorite); // 9200;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GetEventFavorites_Request); // 9201;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientPerfReport); // 9202;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GetEventFavorites_Response); // 9203;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRequestSouvenir); // 9204;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientReportValidation); // 9205;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientRefuseSecureMode); // 9206;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientRequestValidation); // 9207;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_ClientRedeemMissionReward); // 9209;
        HANDLE_MSG(k_EMsgGCCStrike15_ClientDeepStats); // 9210;
        HANDLE_MSG(k_EMsgGCCStrike15_StartAgreementSessionInGame); // 9211;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientInitSystem); // 9212;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_GC2ClientInitSystem_Response); // 9213;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_PrivateQueues); // 9214;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_MatchListTournamentOperatorMgmt); // 9215;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_BetaEnrollment); // 9217;
        HANDLE_MSG(k_EMsgGCCStrike15_v2_SetPlayerLeaderboardSafeName); // 9218;
        HANDLE_MSG(k_EMsgGCBase); // 1000;
        HANDLE_MSG(k_EMsgGCSetItemPosition); // 1001;
        HANDLE_MSG(k_EMsgGCCraft); // 1002;
        HANDLE_MSG(k_EMsgGCCraftResponse); // 1003;
        HANDLE_MSG(k_EMsgGCDelete); // 1004;
        HANDLE_MSG(k_EMsgGCVerifyCacheSubscription); // 1005;
        HANDLE_MSG(k_EMsgGCNameItem); // 1006;
        HANDLE_MSG(k_EMsgGCUnlockCrate); // 1007;
        HANDLE_MSG(k_EMsgGCUnlockCrateResponse); // 1008;
        HANDLE_MSG(k_EMsgGCPaintItem); // 1009;
        HANDLE_MSG(k_EMsgGCPaintItemResponse); // 1010;
        HANDLE_MSG(k_EMsgGCGoldenWrenchBroadcast); // 1011;
        HANDLE_MSG(k_EMsgGCMOTDRequest); // 1012;
        HANDLE_MSG(k_EMsgGCMOTDRequestResponse); // 1013;
        HANDLE_MSG(k_EMsgGCAddItemToSocket_DEPRECATED); // 1014;
        HANDLE_MSG(k_EMsgGCAddItemToSocketResponse_DEPRECATED); // 1015;
        HANDLE_MSG(k_EMsgGCAddSocketToBaseItem_DEPRECATED); // 1016;
        HANDLE_MSG(k_EMsgGCAddSocketToItem_DEPRECATED); // 1017;
        HANDLE_MSG(k_EMsgGCAddSocketToItemResponse_DEPRECATED); // 1018;
        HANDLE_MSG(k_EMsgGCNameBaseItem); // 1019;
        HANDLE_MSG(k_EMsgGCNameBaseItemResponse); // 1020;
        HANDLE_MSG(k_EMsgGCRemoveSocketItem_DEPRECATED); // 1021;
        HANDLE_MSG(k_EMsgGCRemoveSocketItemResponse_DEPRECATED); // 1022;
        HANDLE_MSG(k_EMsgGCCustomizeItemTexture); // 1023;
        HANDLE_MSG(k_EMsgGCCustomizeItemTextureResponse); // 1024;
        HANDLE_MSG(k_EMsgGCUseItemRequest); // 1025;
        HANDLE_MSG(k_EMsgGCUseItemResponse); // 1026;
        HANDLE_MSG(k_EMsgGCGiftedItems_DEPRECATED); // 1027;
        HANDLE_MSG(k_EMsgGCRemoveItemName); // 1030;
        HANDLE_MSG(k_EMsgGCRemoveItemPaint); // 1031;
        HANDLE_MSG(k_EMsgGCGiftWrapItem); // 1032;
        HANDLE_MSG(k_EMsgGCGiftWrapItemResponse); // 1033;
        HANDLE_MSG(k_EMsgGCDeliverGift); // 1034;
        HANDLE_MSG(k_EMsgGCDeliverGiftResponseGiver); // 1035;
        HANDLE_MSG(k_EMsgGCDeliverGiftResponseReceiver); // 1036;
        HANDLE_MSG(k_EMsgGCUnwrapGiftRequest); // 1037;
        HANDLE_MSG(k_EMsgGCUnwrapGiftResponse); // 1038;
        HANDLE_MSG(k_EMsgGCSetItemStyle); // 1039;
        HANDLE_MSG(k_EMsgGCUsedClaimCodeItem); // 1040;
        HANDLE_MSG(k_EMsgGCSortItems); // 1041;
        HANDLE_MSG(k_EMsgGC_RevolvingLootList_DEPRECATED); // 1042;
        HANDLE_MSG(k_EMsgGCLookupAccount); // 1043;
        HANDLE_MSG(k_EMsgGCLookupAccountResponse); // 1044;
        HANDLE_MSG(k_EMsgGCLookupAccountName); // 1045;
        HANDLE_MSG(k_EMsgGCLookupAccountNameResponse); // 1046;
        HANDLE_MSG(k_EMsgGCUpdateItemSchema); // 1049;
        HANDLE_MSG(k_EMsgGCRemoveCustomTexture); // 1051;
        HANDLE_MSG(k_EMsgGCRemoveCustomTextureResponse); // 1052;
        HANDLE_MSG(k_EMsgGCRemoveMakersMark); // 1053;
        HANDLE_MSG(k_EMsgGCRemoveMakersMarkResponse); // 1054;
        HANDLE_MSG(k_EMsgGCRemoveUniqueCraftIndex); // 1055;
        HANDLE_MSG(k_EMsgGCRemoveUniqueCraftIndexResponse); // 1056;
        HANDLE_MSG(k_EMsgGCSaxxyBroadcast); // 1057;
        HANDLE_MSG(k_EMsgGCBackpackSortFinished); // 1058;
        HANDLE_MSG(k_EMsgGCAdjustItemEquippedState); // 1059;
        HANDLE_MSG(k_EMsgGCCollectItem); // 1061;
        HANDLE_MSG(k_EMsgGCItemAcknowledged__DEPRECATED); // 1062;
        HANDLE_MSG(k_EMsgGC_ReportAbuse); // 1065;
        HANDLE_MSG(k_EMsgGC_ReportAbuseResponse); // 1066;
        HANDLE_MSG(k_EMsgGCNameItemNotification); // 1068;
        HANDLE_MSG(k_EMsgGCApplyConsumableEffects); // 1069;
        HANDLE_MSG(k_EMsgGCConsumableExhausted); // 1070;
        HANDLE_MSG(k_EMsgGCShowItemsPickedUp); // 1071;
        HANDLE_MSG(k_EMsgGCClientDisplayNotification); // 1072;
        HANDLE_MSG(k_EMsgGCApplyStrangePart); // 1073;
        HANDLE_MSG(k_EMsgGC_IncrementKillCountAttribute); // 1074;
        HANDLE_MSG(k_EMsgGC_IncrementKillCountResponse); // 1075;
        HANDLE_MSG(k_EMsgGCApplyPennantUpgrade); // 1076;
        HANDLE_MSG(k_EMsgGCSetItemPositions); // 1077;
        HANDLE_MSG(k_EMsgGCApplyEggEssence); // 1078;
        HANDLE_MSG(k_EMsgGCNameEggEssenceResponse); // 1079;
        HANDLE_MSG(k_EMsgGCPaintKitItem); // 1080;
        HANDLE_MSG(k_EMsgGCPaintKitBaseItem); // 1081;
        HANDLE_MSG(k_EMsgGCPaintKitItemResponse); // 1082;
        HANDLE_MSG(k_EMsgGCGiftedItems); // 1083;
        HANDLE_MSG(k_EMsgGCUnlockItemStyle); // 1084;
        HANDLE_MSG(k_EMsgGCUnlockItemStyleResponse); // 1085;
        HANDLE_MSG(k_EMsgGCApplySticker); // 1086;
        HANDLE_MSG(k_EMsgGCItemAcknowledged); // 1087;
        HANDLE_MSG(k_EMsgGCStatTrakSwap); // 1088;
        HANDLE_MSG(k_EMsgGCUserTrackTimePlayedConsecutively); // 1089;
        HANDLE_MSG(k_EMsgGCItemCustomizationNotification); // 1090;
        HANDLE_MSG(k_EMsgGCModifyItemAttribute); // 1091;
        HANDLE_MSG(k_EMsgGCCasketItemAdd); // 1092;
        HANDLE_MSG(k_EMsgGCCasketItemExtract); // 1093;
        HANDLE_MSG(k_EMsgGCCasketItemLoadContents); // 1094;
        HANDLE_MSG(k_EMsgGCTradingBase); // 1500;
        HANDLE_MSG(k_EMsgGCTrading_InitiateTradeRequest); // 1501;
        HANDLE_MSG(k_EMsgGCTrading_InitiateTradeResponse); // 1502;
        HANDLE_MSG(k_EMsgGCTrading_StartSession); // 1503;
        HANDLE_MSG(k_EMsgGCTrading_SetItem); // 1504;
        HANDLE_MSG(k_EMsgGCTrading_RemoveItem); // 1505;
        HANDLE_MSG(k_EMsgGCTrading_UpdateTradeInfo); // 1506;
        HANDLE_MSG(k_EMsgGCTrading_SetReadiness); // 1507;
        HANDLE_MSG(k_EMsgGCTrading_ReadinessResponse); // 1508;
        HANDLE_MSG(k_EMsgGCTrading_SessionClosed); // 1509;
        HANDLE_MSG(k_EMsgGCTrading_CancelSession); // 1510;
        HANDLE_MSG(k_EMsgGCTrading_TradeChatMsg); // 1511;
        HANDLE_MSG(k_EMsgGCTrading_ConfirmOffer); // 1512;
        HANDLE_MSG(k_EMsgGCTrading_TradeTypingChatMsg); // 1513;
        HANDLE_MSG(k_EMsgGCServerBrowser_FavoriteServer); // 1601;
        HANDLE_MSG(k_EMsgGCServerBrowser_BlacklistServer); // 1602;
        HANDLE_MSG(k_EMsgGCServerRentalsBase); // 1700;
        HANDLE_MSG(k_EMsgGCItemPreviewCheckStatus); // 1701;
        HANDLE_MSG(k_EMsgGCItemPreviewStatusResponse); // 1702;
        HANDLE_MSG(k_EMsgGCItemPreviewRequest); // 1703;
        HANDLE_MSG(k_EMsgGCItemPreviewRequestResponse); // 1704;
        HANDLE_MSG(k_EMsgGCItemPreviewExpire); // 1705;
        HANDLE_MSG(k_EMsgGCItemPreviewExpireNotification); // 1706;
        HANDLE_MSG(k_EMsgGCItemPreviewItemBoughtNotification); // 1707;
        HANDLE_MSG(k_EMsgGCDev_NewItemRequest); // 2001;
        HANDLE_MSG(k_EMsgGCDev_NewItemRequestResponse); // 2002;
        HANDLE_MSG(k_EMsgGCDev_PaintKitDropItem); // 2003;
        HANDLE_MSG(k_EMsgGCStoreGetUserData); // 2500;
        HANDLE_MSG(k_EMsgGCStoreGetUserDataResponse); // 2501;
        HANDLE_MSG(k_EMsgGCStorePurchaseInit_DEPRECATED); // 2502;
        HANDLE_MSG(k_EMsgGCStorePurchaseInitResponse_DEPRECATED); // 2503;
        HANDLE_MSG(k_EMsgGCStorePurchaseFinalize); // 2504;
        HANDLE_MSG(k_EMsgGCStorePurchaseFinalizeResponse); // 2505;
        HANDLE_MSG(k_EMsgGCStorePurchaseCancel); // 2506;
        HANDLE_MSG(k_EMsgGCStorePurchaseCancelResponse); // 2507;
        HANDLE_MSG(k_EMsgGCStorePurchaseQueryTxn); // 2508;
        HANDLE_MSG(k_EMsgGCStorePurchaseQueryTxnResponse); // 2509;
        HANDLE_MSG(k_EMsgGCStorePurchaseInit); // 2510;
        HANDLE_MSG(k_EMsgGCStorePurchaseInitResponse); // 2511;
        HANDLE_MSG(k_EMsgGCBannedWordListRequest); // 2512;
        HANDLE_MSG(k_EMsgGCBannedWordListResponse); // 2513;
        HANDLE_MSG(k_EMsgGCToGCBannedWordListBroadcast); // 2514;
        HANDLE_MSG(k_EMsgGCToGCBannedWordListUpdated); // 2515;
        HANDLE_MSG(k_EMsgGCToGCDirtySDOCache); // 2516;
        HANDLE_MSG(k_EMsgGCToGCDirtyMultipleSDOCache); // 2517;
        HANDLE_MSG(k_EMsgGCToGCUpdateSQLKeyValue); // 2518;
        HANDLE_MSG(k_EMsgGCToGCIsTrustedServer); // 2519;
        HANDLE_MSG(k_EMsgGCToGCIsTrustedServerResponse); // 2520;
        HANDLE_MSG(k_EMsgGCToGCBroadcastConsoleCommand); // 2521;
        HANDLE_MSG(k_EMsgGCServerVersionUpdated); // 2522;
        HANDLE_MSG(k_EMsgGCToGCWebAPIAccountChanged); // 2524;
        HANDLE_MSG(k_EMsgGCRequestAnnouncements); // 2525;
        HANDLE_MSG(k_EMsgGCRequestAnnouncementsResponse); // 2526;
        HANDLE_MSG(k_EMsgGCRequestPassportItemGrant); // 2527;
        HANDLE_MSG(k_EMsgGCClientVersionUpdated); // 2528;
        HANDLE_MSG(k_EMsgGCAdjustItemEquippedStateMulti); // 2529;
        HANDLE_MSG(k_EMsgGCRecurringSubscriptionStatus); // 2530;
        HANDLE_MSG(k_EMsgGCAdjustEquipSlots); // 2531;
        HANDLE_MSG(k_EMsgGCClientWelcome); // 4004;
        HANDLE_MSG(k_EMsgGCServerWelcome); // 4005;
        HANDLE_MSG(k_EMsgGCClientHello); // 4006;
        HANDLE_MSG(k_EMsgGCServerHello); // 4007;
        HANDLE_MSG(k_EMsgGCClientConnectionStatus); // 4009;
        HANDLE_MSG(k_EMsgGCServerConnectionStatus); // 4010;
        HANDLE_MSG(k_EMsgGCClientHelloPartner); // 4011;
        HANDLE_MSG(k_EMsgGCClientHelloPW); // 4012;
        HANDLE_MSG(k_EMsgGCClientHelloR2); // 4013;
        HANDLE_MSG(k_EMsgGCClientHelloR3); // 4014;
        HANDLE_MSG(k_EMsgGCClientHelloR4); // 4015;
        HANDLE_MSG(k_EMsgUpdateSessionIP); // 154;
        HANDLE_MSG(k_EMsgRequestSessionIP); // 155;
        HANDLE_MSG(k_EMsgRequestSessionIPResponse); // 156;

        HANDLE_MSG(k_ESOMsg_Create);
        HANDLE_MSG(k_ESOMsg_Update);
        HANDLE_MSG(k_ESOMsg_Destroy);
        HANDLE_MSG(k_ESOMsg_CacheSubscribed);
        HANDLE_MSG(k_ESOMsg_CacheUnsubscribed);
        HANDLE_MSG(k_ESOMsg_UpdateMultiple);
        HANDLE_MSG(k_ESOMsg_CacheSubscriptionCheck);
        HANDLE_MSG(k_ESOMsg_CacheSubscriptionRefresh);
    }

    static thread_local char buffer[16];
    snprintf(buffer, sizeof(buffer), "%u", type);
    return buffer;
}
