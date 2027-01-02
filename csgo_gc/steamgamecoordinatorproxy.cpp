#include "stdafx.h"
#include "steamgamecoordinatorproxy.h"
#include "gc_client.h"
#include "gc_server.h"
#include "steam_callbacks.h"

struct SteamNetworkingIdentity;

#include <steam/steam_api.h>
#include <steam/steam_gameserver.h>

#include "networking_client.h"
#include "networking_server.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef SendMessage

// the Major scoreboard. server.dll copies an event name and stage from the GC's
// reservation message into the game rules when a map loads, and the scoreboard shows
// them to everyone. the public server.dll never fills that message, so point it at
// our own strings for the map load and take them away again afterwards
static void SetScoreboardEvent(const std::string &name, const std::string &stage)
{
    static char nameText[260], stageText[260];
    static uint32_t nameString[6], stageString[6]; // std::string: pointer, size at 4, capacity at 5
    static uint32_t event[14]; // TournamentEvent: name at 5, stage name at 8, has bits at 12

    auto server = reinterpret_cast<uint8_t *>(GetModuleHandleA("server.dll"));
    if (!server)
    {
        return;
    }

    // the static reservation message and its vtable in this build's server.dll
    uint32_t *reservation = reinterpret_cast<uint32_t *>(server + 0x998f20);
    if (reservation[0] != static_cast<uint32_t>(reinterpret_cast<uintptr_t>(server + 0x6edf68)))
    {
        Platform::Print("TEST: unknown server.dll, no event on the scoreboard\n");
        return;
    }

    uint32_t &tournamentEvent = reservation[0x70 / 4];
    uint32_t &hasBits = reservation[0xa4 / 4];

    if (name.empty())
    {
        tournamentEvent = 0; // it must not try to free our memory on exit
        hasBits &= ~0x400u;
        return;
    }

    auto address = [](const void *pointer) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer)); };
    auto fill = [&](uint32_t *string, char *text, const std::string &value)
    {
        std::strncpy(text, value.c_str(), 259);
        string[0] = address(text);
        string[4] = static_cast<uint32_t>(std::strlen(text));
        string[5] = 259;
    };

    fill(nameString, nameText, name);
    fill(stageString, stageText, stage);
    event[5] = address(nameString);
    event[8] = address(stageString);
    event[12] = (1 << 2) | (1 << 7); // has event_name, has event_stage_name
    tournamentEvent = address(event);
    hasBits |= 0x400; // has tournament_event
    Platform::Print("TEST: scoreboard event \"{}\", \"{}\"\n", name, stage);
}

// the scoreboard's "Viewers:" line comes from the hltv_status game event. the hub
// makes up the number and keeps viewers.txt fresh while a Major match is running
static void SendViewers()
{
    static time_t nextTime;
    if (time(nullptr) < nextTime)
    {
        return;
    }
    nextTime = time(nullptr) + 5; // often, so a reconnected player gets it soon

    std::error_code error;
    const auto written = std::filesystem::last_write_time("csgo_gc/viewers.txt", error);
    if (error || std::filesystem::file_time_type::clock::now() - written > std::chrono::seconds{ 60 })
    {
        return; // no match, or the hub is gone
    }

    int viewers = 0;
    if (!(std::ifstream{ "csgo_gc/viewers.txt" } >> viewers))
    {
        return;
    }

    using CreateInterfaceFn = void *(*)(const char *, int *);
    HMODULE engine = GetModuleHandleA("engine.dll");
    auto createInterface = engine ? reinterpret_cast<CreateInterfaceFn>(GetProcAddress(engine, "CreateInterface")) : nullptr;
    void *manager = createInterface ? createInterface("GAMEEVENTSMANAGER002", nullptr) : nullptr;
    if (!manager)
    {
        return;
    }

    // IGameEventManager2: CreateEvent is entry 7, FireEvent 8. IGameEvent: SetInt 13
    void **functions = *static_cast<void ***>(manager);
    using CreateFn = void *(__thiscall *)(void *, const char *, bool, int *);
    void *event = reinterpret_cast<CreateFn>(functions[7])(manager, "hltv_status", true, nullptr);
    if (!event)
    {
        return;
    }

    using SetIntFn = void(__thiscall *)(void *, const char *, int);
    reinterpret_cast<SetIntFn>((*static_cast<void ***>(event))[13])(event, "clients", viewers);

    using FireFn = bool(__thiscall *)(void *, void *, bool);
    reinterpret_cast<FireFn>(functions[8])(manager, event, false);
}

// when the game asks for a match, load the vetoed map, then reserve this server
// for that player. runs on the server's main thread, engine functions aren't safe elsewhere
static void CheckMatchRequest()
{
    static std::string pendingAccounts; // "[id][id]" in hex
    static std::string pendingSeats; // same format, CT players first then T
    static time_t reserveTime;
    static uint64_t pendingReservation;
    static uint64_t lastReservation; // kept for the later maps of a series
    static std::string reseatCommand;
    static time_t reseatTime;
    static bool restoring; // reserving the running match again, without a map load
    static time_t clearEventTime; // when the map has surely read the event

    if (clearEventTime && time(nullptr) >= clearEventTime)
    {
        SetScoreboardEvent({}, {});
        clearEventTime = 0;
    }

    // first line "map account account ...", second line the accounts in seat order,
    // third line "next" for a later map of a series, "everyone" for a first map
    // where votes should need every player, or "restore" for a match the empty
    // server has forgotten. "event" and "stage" lines are for a Major's scoreboard
    std::string map, requestAccounts, requestSeats;
    bool nextMap = false;
    bool everyoneVotes = false;
    bool restore = false;
    std::string eventName, eventStage;
    {
        std::ifstream request{ "csgo_gc/match_request.txt" };
        std::string line;
        uint32_t accountId = 0;
        std::getline(request, line);
        std::istringstream accountWords{ line };
        accountWords >> map;
        while (accountWords >> accountId)
        {
            requestAccounts += std::format("[{:x}]", accountId);
        }
        std::getline(request, line);
        std::istringstream seatWords{ line };
        while (seatWords >> accountId)
        {
            requestSeats += std::format("[{:x}]", accountId);
        }
        while (std::getline(request, line))
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("next")) nextMap = true;
            else if (line.starts_with("everyone")) everyoneVotes = true;
            else if (line.starts_with("restore")) restore = true;
            else if (line.starts_with("event ")) eventName = line.substr(6);
            else if (line.starts_with("stage ")) eventStage = line.substr(6);
        }
    }

    if (!requestAccounts.empty())
    {
        std::remove("csgo_gc/match_request.txt");
    }
    else if ((pendingAccounts.empty() || time(nullptr) < reserveTime)
        && (reseatCommand.empty() || time(nullptr) < reseatTime))
    {
        return;
    }

    using CreateInterfaceFn = void *(*)(const char *, int *);
    HMODULE engine = GetModuleHandleA("engine.dll");
    auto createInterface = engine ? reinterpret_cast<CreateInterfaceFn>(GetProcAddress(engine, "CreateInterface")) : nullptr;
    void *server = createInterface ? createInterface("VEngineServer023", nullptr) : nullptr;
    if (!server)
    {
        Platform::Print("TEST: could not get the engine interface\n");
        return;
    }

    void **functions = *static_cast<void ***>(server);

    if (!requestAccounts.empty() && restore)
    {
        // same reservation id, so the reconnect button still matches. no id means
        // the server was restarted and there is nothing to bring back
        if (lastReservation)
        {
            restoring = true;
            pendingReservation = lastReservation;
            pendingAccounts = requestAccounts;
            pendingSeats = requestSeats;
            reserveTime = time(nullptr);
        }
        return;
    }

    if (!requestAccounts.empty())
    {
        // VEngineServer::ServerCommand is entry 37. the map load blocks the server,
        // so a few seconds later it's either done or frames haven't run yet
        using CommandFn = void(__thiscall *)(void *, const char *);
        std::string command = std::format("changelevel {}\n", map);
        reseatCommand.clear();

        // before the changelevel below. without event lines this clears it
        SetScoreboardEvent(eventName, eventStage);
        clearEventTime = time(nullptr) + 30;

        if (nextMap && lastReservation)
        {
            // the players stay connected, so keep their reservation. do it like the first
            // map: only the real accounts while loading, the seats afterwards. empty
            // seats present at load seem to count as voters who never vote
            std::string present = std::format("sv_mmqueue_reservation \"Q{:x},{:x},1:{}\"\n",
                lastReservation, lastReservation, requestAccounts);
            reseatCommand = std::format("sv_mmqueue_reservation \"Q{:x},{:x},1:{}\"\n",
                lastReservation, lastReservation, requestSeats);
            reseatTime = time(nullptr) + 5;
            std::string backup = std::format("mp_backup_round_file backup_{:x}_{}\n", lastReservation, map);
            reinterpret_cast<CommandFn>(functions[37])(server, present.c_str());
            reinterpret_cast<CommandFn>(functions[37])(server, backup.c_str());
            reinterpret_cast<CommandFn>(functions[37])(server, command.c_str());
            pendingAccounts.clear();
            Platform::Print("TEST: next map {}, seats {}\n", map, requestSeats);
            return;
        }

        restoring = false;
        pendingReservation = static_cast<uint64_t>(time(nullptr));
        if (everyoneVotes)
        {
            // there while the map loads, like on the later maps of a series
            std::string present = std::format("sv_mmqueue_reservation \"Q{:x},{:x},1:{}\"\n",
                pendingReservation, pendingReservation, requestAccounts);
            reinterpret_cast<CommandFn>(functions[37])(server, present.c_str());
        }
        reinterpret_cast<CommandFn>(functions[37])(server, command.c_str());

        pendingAccounts = requestAccounts;
        pendingSeats = requestSeats;
        reserveTime = time(nullptr) + 5;
        Platform::Print("TEST: changing map to {}\n", map);
        return;
    }

    if (!reseatCommand.empty())
    {
        using CommandFn = void(__thiscall *)(void *, const char *);
        reinterpret_cast<CommandFn>(functions[37])(server, reseatCommand.c_str());
        reseatCommand.clear();
        return;
    }

    std::string accounts = pendingAccounts;
    pendingAccounts.clear();

    // VEngineServer::ReserveServerForQueuedGame is entry 148 in this build's engine.dll
    using ReserveFn = bool(__thiscall *)(void *, const char *);
    ReserveFn reserve = reinterpret_cast<ReserveFn>(functions[148]);

    // "Q<reservation>,<match>,1:[account][account]" all hex except the 1
    uint64_t reservationId = pendingReservation;
    std::string text = std::format("Q{:x},{:x},1:{}", reservationId, reservationId, accounts);
    bool result = reserve(server, text.c_str());
    Platform::Print("TEST: ReserveServerForQueuedGame(\"{}\") returned {}\n", text, result ? 1 : 0);

    if (result && !pendingSeats.empty())
    {
        // only the accounts above have to accept. the text setting is what the game
        // code reads to pick sides, so change it afterwards to the seat order
        using CommandFn = void(__thiscall *)(void *, const char *);
        std::string command = std::format("sv_mmqueue_reservation \"Q{:x},{:x},1:{}\"\n",
            reservationId, reservationId, pendingSeats);
        reinterpret_cast<CommandFn>(functions[37])(server, command.c_str());
        Platform::Print("TEST: seats {}\n", pendingSeats);
    }

    // the backup file names and the hub's answer are already set for this match
    if (result && !restoring)
    {
        lastReservation = reservationId;

        // each match gets its own round backup files. the backup vote lists only 10,
        // highest round number first, so older matches' files would crowd out this one
        using CommandFn = void(__thiscall *)(void *, const char *);
        std::string backup = std::format("mp_backup_round_file backup_{:x}\n", reservationId);
        reinterpret_cast<CommandFn>(functions[37])(server, backup.c_str());

        {
            std::ofstream ready{ "csgo_gc/match_ready.tmp" };
            ready << reservationId << '\n';
        }
        std::rename("csgo_gc/match_ready.tmp", "csgo_gc/match_ready.txt");
    }
}
#else
static void CheckMatchRequest()
{
}

static void SendViewers()
{
}
#endif

static uint64_t GetUserSteamId(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user)
{
    ISteamUser *interface = steamClient.GetISteamUser(user, pipe, STEAMUSER_INTERFACE_VERSION);
    if (!interface)
    {
        Platform::Error("Could not get %s", STEAMUSER_INTERFACE_VERSION);
    }

    CSteamID steamId = interface->GetSteamID();
    assert(steamId.IsValid());
    return steamId.ConvertToUint64();
}

static ISteamNetworkingMessages *GetSteamNetworkingMessages(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user)
{
    void *interface = steamClient.GetISteamGenericInterface(user, pipe, STEAMNETWORKINGMESSAGES_INTERFACE_VERSION);
    if (!interface)
    {
        Platform::Error("Could not get %s", STEAMNETWORKINGMESSAGES_INTERFACE_VERSION);
    }

    return static_cast<ISteamNetworkingMessages *>(interface);
}

static ISteamGameServer *GetSteamGameServer(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user)
{
    ISteamGameServer *interface = steamClient.GetISteamGameServer(user, pipe, STEAMGAMESERVER_INTERFACE_VERSION);
    if (!interface)
    {
        Platform::Error("Could not get %s", STEAMGAMESERVER_INTERFACE_VERSION);
    }

    return interface;
}

class SteamGameCoordinatorProxyClient final : public SteamGameCoordinatorProxy
{
public:
    SteamGameCoordinatorProxyClient(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user, CCallbackMgr &callbackMgr);

    SharedGC &GetGC() override;
    void RunFrame() override;

private:
    ClientGC m_gc;
    NetworkingClient m_networking;
};

class SteamGameCoordinatorProxyServer final : public SteamGameCoordinatorProxy
{
public:
    SteamGameCoordinatorProxyServer(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user, CCallbackMgr &callbackMgr);

    SharedGC &GetGC() override;
    void RunFrame() override;

private:
    ServerGC m_gc;
    NetworkingServer m_networking;
    ISteamGameServer *const m_steamGameServer;
};

SteamGameCoordinatorProxy::SteamGameCoordinatorProxy(CCallbackMgr &callbackMgr)
    : m_callbackMgr{ callbackMgr }
{
}

SteamGameCoordinatorProxy::~SteamGameCoordinatorProxy()
{
}

PROXY_FUNC(EGCResults, SteamGameCoordinatorProxy::SendMessage, uint32 unMsgType, const void *pubData, uint32 cubData)
{
    GetGC().PostToGC(GCEvent::Message, unMsgType, pubData, cubData);
    return k_EGCResultOK;
}

PROXY_FUNC(bool, SteamGameCoordinatorProxy::IsMessageAvailable, uint32 *pcubMsgSize)
{
    if (m_messages.empty())
    {
        return false;
    }

    Message &message = m_messages.front();
    *pcubMsgSize = static_cast<uint32_t>(message.buffer.size());
    return true;
}

PROXY_FUNC(EGCResults, SteamGameCoordinatorProxy::RetrieveMessage, uint32 *punMsgType, void *pubDest, uint32 cubDest, uint32 *pcubMsgSize)
{
    if (m_messages.empty())
    {
        *pcubMsgSize = 0;
        return k_EGCResultNoMessage;
    }

    Message &message = m_messages.front();
    *punMsgType = message.type;
    *pcubMsgSize = static_cast<uint32_t>(message.buffer.size());

    if (cubDest < message.buffer.size())
    {
        return k_EGCResultBufferTooSmall;
    }

    memcpy(pubDest, message.buffer.data(), message.buffer.size());
    m_messages.pop_front();
    return k_EGCResultOK;
}

void SteamGameCoordinatorProxy::AddMessage(uint32_t type, std::vector<uint8_t> &&buffer)
{
    Message &dest = m_messages.emplace_back();
    dest.type = type;
    dest.buffer = std::move(buffer);

    GCMessageAvailable_t param{};
    param.m_nMessageSize = static_cast<uint32_t>(m_messages.front().buffer.size());
    m_callbackMgr.QueueCallback(param);
}

SteamGameCoordinatorProxyClient::SteamGameCoordinatorProxyClient(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user, CCallbackMgr &callbackMgr)
    : SteamGameCoordinatorProxy{ callbackMgr }
    , m_gc{ GetUserSteamId(steamClient, pipe, user) }
    , m_networking{ GetSteamNetworkingMessages(steamClient, pipe, user), m_gc }
{
}

SharedGC &SteamGameCoordinatorProxyClient::GetGC()
{
    return m_gc;
}

void SteamGameCoordinatorProxyClient::RunFrame()
{
    // poll events
    std::vector<EventData> events;
    m_gc.GetHostEvents(events);

    for (EventData &event : events)
    {
        switch (static_cast<HostEvent>(event.type))
        {
        case HostEvent::Message:
            AddMessage(static_cast<uint32_t>(event.id), std::move(event.buffer));
            break;

        case HostEvent::NetMessage:
            m_networking.SendMessage(event.id, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()));
            break;

        case HostEvent::CloseChannel:
            m_networking.CloseChannel(event.id);
            break;

        case HostEvent::MicroTransactionResponse:
        {
            Platform::Print("Spoofing MicroTxnAuthorizationResponse_t\n");

            MicroTxnAuthorizationResponse_t response{};
            response.m_bAuthorized = 1;
            m_callbackMgr.QueueCallback(response);
            break;
        }

        default:
            assert(false);
            break;
        }
    }

    // stupid hack to test the inventory editor
    m_gc.PostToGC(GCEvent::Tick, 0, nullptr, 0);

    // poll networking
    m_networking.Update();
}

SteamGameCoordinatorProxyServer::SteamGameCoordinatorProxyServer(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user, CCallbackMgr &callbackMgr)
    : SteamGameCoordinatorProxy{ callbackMgr }
    , m_networking{ GetSteamNetworkingMessages(steamClient, pipe, user), m_gc }
    , m_steamGameServer{ GetSteamGameServer(steamClient, pipe, user) }
{
}

SharedGC &SteamGameCoordinatorProxyServer::GetGC()
{
    return m_gc;
}

void SteamGameCoordinatorProxyServer::RunFrame()
{
    // only run server gc when logged on as an attempt to more accurately mimic real gc behaviour
    // FIXME: does csgo handle CMsgConnectionStatus?
    if (!m_steamGameServer->BLoggedOn())
    {
        return;
    }

    // poll events
    std::vector<EventData> events;
    m_gc.GetHostEvents(events);

    for (EventData &event : events)
    {
        switch (static_cast<HostEvent>(event.type))
        {
        case HostEvent::Message:
            AddMessage(static_cast<uint32_t>(event.id), std::move(event.buffer));
            break;

        case HostEvent::NetMessage:
            m_networking.SendMessage(event.id, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()));
            break;

        case HostEvent::CloseChannel:
            m_networking.CloseChannel(event.id);
            break;

        default:
            assert(false);
            break;
        }
    }

    CheckMatchRequest();
    SendViewers();

    // FIXME: remove this later
    m_gc.PostToGC(GCEvent::Tick, 0, nullptr, 0);

    m_networking.Update();
}

std::unique_ptr<SteamGameCoordinatorProxy> CreateSteamGameCoordinatorProxyClient(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user, CCallbackMgr &callbackMgr)
{
    return std::make_unique<SteamGameCoordinatorProxyClient>(steamClient, pipe, user, callbackMgr);
}

std::unique_ptr<SteamGameCoordinatorProxy> CreateSteamGameCoordinatorProxyServer(ISteamClient &steamClient, HSteamPipe pipe, HSteamUser user, CCallbackMgr &callbackMgr)
{
    return std::make_unique<SteamGameCoordinatorProxyServer>(steamClient, pipe, user, callbackMgr);
}
