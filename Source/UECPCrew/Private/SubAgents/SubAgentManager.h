// Copyright 2026, BlueprintsLab, All rights reserved
//
// Sub-agents: workers an agent spawns from its own chat. Each one runs in its own background
// chat (its own agent session), several in parallel, and reports back to the chat that spawned it.
//
// Unlike a Crew run (a template with roles and checkpoints the user sets up beforehand), sub-agents
// are created on the fly by the agent with the `agents` tools, while it is working.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"

class IUECPToolDispatcher;

namespace UECPCrew
{
	enum class ESubAgentState : uint8 { Queued, Running, Done, Failed, Stopped };
	enum class ESubAgentAccess : uint8
	{
		Read,   // read-only tools
		Write,  // may edit, but destructive tools are refused (no prompt can be answered in the background)
		Full    // may edit and run destructive tools without a prompt
	};

	struct FSubAgent
	{
		FString Id;            // short id shown to the agent ("a1", "a2"...)
		FString ChatId;        // the worker's own chat
		FString ParentChatId;  // who spawned it ("" when spawned from an external MCP client)
		FString Name;
		FString Task;
		ESubAgentAccess Access = ESubAgentAccess::Write;
		ESubAgentState  State  = ESubAgentState::Queued;
		FDateTime CreatedAt;
		FDateTime StartedAt;
		FDateTime EndedAt;
		int32   Turns = 0;
		FString Result;        // last assistant text
		FString Error;
		bool    bReported = false; // included in a report already sent to the parent
		int32   CollectTicks = 0;  // >0 while waiting for the final message to land in the chat history
		bool    bTurnSucceeded = false;
	};

	class FSubAgentManager
	{
	public:
		static FSubAgentManager& Get();

		void Initialize();
		void Shutdown();

		// Tool entry points. Return false + OutError on refusal.
		bool Spawn(const FString& ParentChatId, const FString& Name, const FString& Task, const FString& AccessStr,
			FSubAgent& OutAgent, FString& OutError);
		bool SendFollowUp(const FString& CallerChatId, const FString& AgentId, const FString& Message, FString& OutError);
		int32 Stop(const FString& CallerChatId, const FString& AgentId, FString& OutError); // AgentId "all" stops every worker of the caller
		const FSubAgent* Find(const FString& CallerChatId, const FString& AgentId) const;
		TArray<FSubAgent> ListFor(const FString& ParentChatId) const;

		// Gates consulted for every tool call of every chat (cheap map lookup for non-workers).
		bool IsSubAgentChat(const FString& ChatId) const { return ByChat.Contains(ChatId); }
		bool IsToolAllowed(const FString& ChatId, FName ToolName, FString& OutDenyReason) const;
		bool ShouldAutoApproveDestructive(const FString& ChatId) const;
		int32 UnattendedAccess(const FString& ChatId) const; // 0 none, 1 read, 2 write, 3 full

		// UI: every worker, newest first, as a JSON array.
		FString StateJson() const;
		FSimpleMulticastDelegate& OnChanged() { return ChangedDelegate; }

		static const TCHAR* StateName(ESubAgentState S);
		static const TCHAR* AccessName(ESubAgentAccess A);

	private:
		void StartAgent(FSubAgent& A);
		void PumpQueue(const FString& ParentChatId);
		void HandleTurnEnded(const FString& ChatId, bool bSuccess);
		void Finalize(FSubAgent& A);
		void MaybeReportToParent(const FString& ParentChatId);
		bool Tick(float Dt);
		int32 RunningCount(const FString& ParentChatId) const;
		FSubAgent* FindMutable(const FString& AgentId);

		TArray<TSharedPtr<FSubAgent>> Agents;
		TMap<FString, TSharedPtr<FSubAgent>> ByChat;
		int32 NextId = 1;
		FDelegateHandle TurnEndedHandle;
		FTSTicker::FDelegateHandle TickHandle;
		FSimpleMulticastDelegate ChangedDelegate;
		bool bInitialized = false;
	};

	namespace SubAgentTools
	{
		void RegisterAll(IUECPToolDispatcher& Dispatcher);
		void UnregisterAll(IUECPToolDispatcher& Dispatcher);
	}
}
