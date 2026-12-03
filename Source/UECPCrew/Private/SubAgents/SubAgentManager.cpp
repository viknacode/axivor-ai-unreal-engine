// Copyright 2026, BlueprintsLab, All rights reserved

#include "SubAgentManager.h"

#include "UECPCoreModule.h"
#include "UECPCrewModule.h"
#include "Managers/SettingsManager.h"
#include "Services/IUECPArchitectService.h"
#include "Services/IUECPToolDispatcher.h"
#include "Services/UECPToolSafety.h"
#include "Types/CallerContext.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/ConfigCacheIni.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace UECPCrew
{
namespace
{
	int32 ConfigInt(const TCHAR* Key, int32 Default, int32 Min, int32 Max)
	{
		int32 V = Default;
		GConfig->GetInt(TEXT("BpGeneratorUltimate"), Key, V, FSettingsManager::GetGlobalConfigPath());
		return FMath::Clamp(V, Min, Max);
	}
	// How many workers of one chat run at the same time; the rest wait in a queue.
	int32 MaxConcurrent()  { return ConfigInt(TEXT("SubAgentMaxConcurrent"), 4, 1, 12); }
	// How many workers one chat may create in total before it must stop and report.
	int32 MaxPerChat()     { return ConfigInt(TEXT("SubAgentMaxPerChat"), 16, 1, 64); }
	int32 TimeoutMinutes() { return ConfigInt(TEXT("SubAgentTimeoutMinutes"), 20, 1, 240); }

	FString LastAssistantText(const TArray<TSharedPtr<FJsonValue>>& History)
	{
		for (int32 i = History.Num() - 1; i >= 0; --i)
		{
			const TSharedPtr<FJsonObject> Msg = History[i].IsValid() ? History[i]->AsObject() : nullptr;
			if (!Msg.IsValid()) continue;
			FString Role;
			Msg->TryGetStringField(TEXT("role"), Role);
			if (Role != TEXT("model")) continue;
			const TArray<TSharedPtr<FJsonValue>>* Parts = nullptr;
			if (!Msg->TryGetArrayField(TEXT("parts"), Parts) || !Parts || Parts->Num() == 0) continue;
			const TSharedPtr<FJsonObject> P0 = (*Parts)[0].IsValid() ? (*Parts)[0]->AsObject() : nullptr;
			if (!P0.IsValid()) continue;
			FString Text;
			P0->TryGetStringField(TEXT("text"), Text);
			if (!Text.TrimStartAndEnd().IsEmpty()) return Text;
		}
		return FString();
	}

	FString BuildBrief(const FSubAgent& A)
	{
		const TCHAR* AccessLine =
			A.Access == ESubAgentAccess::Read  ? TEXT("You have READ-ONLY access: inspect and report, do not try to change anything.") :
			A.Access == ESubAgentAccess::Write ? TEXT("You may create and edit assets. Destructive tools (delete, clear, overwrite) are refused for you; if the task needs one, say so in your report instead of working around it.") :
			                                     TEXT("You have full access, including destructive tools. Nobody will confirm them for you, so be deliberate.");
		return FString::Printf(TEXT(
			"[SUB-AGENT TASK]\n"
			"You are a background worker named \"%s\", started by another agent that is coordinating a larger job. "
			"Nobody is reading this chat live: do not ask questions, do not wait for approval. Work alone until the task is done or you are truly blocked.\n\n"
			"%s\n"
			"Other workers may be running in parallel: touch only what your task names.\n"
			"You cannot start workers of your own.\n\n"
			"TASK:\n%s\n\n"
			"When you finish, your LAST message is your report to the coordinator. Make it self-contained and short:\n"
			"- RESULT: done | partial | blocked\n"
			"- WHAT CHANGED: asset paths created or edited (or \"nothing\")\n"
			"- VERIFIED: what you compiled or checked, and the outcome\n"
			"- OPEN: anything left, with the exact error if something failed"),
			*A.Name, AccessLine, *A.Task);
	}
}

const TCHAR* FSubAgentManager::StateName(ESubAgentState S)
{
	switch (S)
	{
	case ESubAgentState::Queued:  return TEXT("queued");
	case ESubAgentState::Running: return TEXT("running");
	case ESubAgentState::Done:    return TEXT("done");
	case ESubAgentState::Failed:  return TEXT("failed");
	default:                      return TEXT("stopped");
	}
}
const TCHAR* FSubAgentManager::AccessName(ESubAgentAccess A)
{
	return A == ESubAgentAccess::Read ? TEXT("read") : (A == ESubAgentAccess::Full ? TEXT("full") : TEXT("write"));
}

FSubAgentManager& FSubAgentManager::Get()
{
	static FSubAgentManager Instance;
	return Instance;
}

void FSubAgentManager::Initialize()
{
	if (bInitialized || !IUECPCoreModule::IsAvailable()) return;
	bInitialized = true;
	TurnEndedHandle = IUECPCoreModule::Get().GetArchitectService().OnTurnEnded().AddLambda(
		[this](const FString& ChatId, bool bSuccess) { HandleTurnEnded(ChatId, bSuccess); });
	TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FSubAgentManager::Tick), 1.0f);
}

void FSubAgentManager::Shutdown()
{
	if (!bInitialized) return;
	bInitialized = false;
	FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
	if (IUECPCoreModule::IsAvailable())
		IUECPCoreModule::Get().GetArchitectService().OnTurnEnded().Remove(TurnEndedHandle);
	Agents.Reset();
	ByChat.Reset();
}

int32 FSubAgentManager::RunningCount(const FString& ParentChatId) const
{
	int32 N = 0;
	for (const TSharedPtr<FSubAgent>& A : Agents)
		if (A->ParentChatId == ParentChatId && A->State == ESubAgentState::Running) ++N;
	return N;
}

FSubAgent* FSubAgentManager::FindMutable(const FString& AgentId)
{
	for (const TSharedPtr<FSubAgent>& A : Agents)
		if (A->Id.Equals(AgentId, ESearchCase::IgnoreCase) || A->ChatId == AgentId) return A.Get();
	return nullptr;
}

const FSubAgent* FSubAgentManager::Find(const FString& CallerChatId, const FString& AgentId) const
{
	for (const TSharedPtr<FSubAgent>& A : Agents)
	{
		if (!(A->Id.Equals(AgentId, ESearchCase::IgnoreCase) || A->ChatId == AgentId)) continue;
		// A chat only sees the workers it started. External MCP callers (no chat) see their own ("" parent).
		if (A->ParentChatId == CallerChatId) return A.Get();
	}
	return nullptr;
}

TArray<FSubAgent> FSubAgentManager::ListFor(const FString& ParentChatId) const
{
	TArray<FSubAgent> Out;
	for (const TSharedPtr<FSubAgent>& A : Agents)
		if (A->ParentChatId == ParentChatId) Out.Add(*A);
	return Out;
}

bool FSubAgentManager::Spawn(const FString& ParentChatId, const FString& Name, const FString& Task, const FString& AccessStr,
	FSubAgent& OutAgent, FString& OutError)
{
	Initialize();
	if (ByChat.Contains(ParentChatId))
	{
		OutError = TEXT("Sub-agents cannot start sub-agents. Finish your own task and report back.");
		return false;
	}
	if (Task.TrimStartAndEnd().Len() < 12)
	{
		OutError = TEXT("'task' is too short. Write a complete, self-contained brief: the goal, the asset paths involved, what 'done' means, and what to check.");
		return false;
	}
	int32 Total = 0;
	for (const TSharedPtr<FSubAgent>& A : Agents) if (A->ParentChatId == ParentChatId) ++Total;
	if (Total >= MaxPerChat())
	{
		OutError = FString::Printf(TEXT("This chat already created %d sub-agents (limit %d). Report to the user before starting more."), Total, MaxPerChat());
		return false;
	}

	TSharedPtr<FSubAgent> A = MakeShared<FSubAgent>();
	A->Id = FString::Printf(TEXT("a%d"), NextId++);
	A->ParentChatId = ParentChatId;
	A->Name = Name.TrimStartAndEnd().IsEmpty() ? FString::Printf(TEXT("Worker %s"), *A->Id) : Name.TrimStartAndEnd().Left(48);
	A->Task = Task.TrimStartAndEnd();
	const FString Acc = AccessStr.ToLower();
	A->Access = (Acc == TEXT("read") || Acc == TEXT("read_only") || Acc == TEXT("readonly")) ? ESubAgentAccess::Read
	          : (Acc == TEXT("full") ? ESubAgentAccess::Full : ESubAgentAccess::Write);
	A->CreatedAt = FDateTime::UtcNow();
	A->State = ESubAgentState::Queued;
	Agents.Add(A);

	// Chats are created from the ticker, not from inside this tool call: the caller's own turn is
	// still running and creating a chat swaps the visible conversation for an instant.
	OutAgent = *A;
	ChangedDelegate.Broadcast();
	return true;
}

void FSubAgentManager::StartAgent(FSubAgent& A)
{
	IUECPArchitectService& Arch = IUECPCoreModule::Get().GetArchitectService();
	const FString Previous = Arch.GetActiveChatID();

	Arch.NewChat();
	const FString NewChatId = Arch.GetActiveChatID();
	if (NewChatId.IsEmpty() || NewChatId == Previous || ByChat.Contains(NewChatId))
	{
		A.State = ESubAgentState::Failed;
		A.Error = TEXT("Could not create a chat for this worker.");
		A.EndedAt = FDateTime::UtcNow();
		if (!Previous.IsEmpty()) Arch.SwitchChat(Previous);
		return;
	}
	A.ChatId = NewChatId;
	Arch.SetChatDisplayName(NewChatId, FString::Printf(TEXT("↳ %s"), *A.Name));
	Arch.SetInteractionModeForChat(NewChatId, TEXT("auto")); // access is enforced by IsToolAllowed, not by the chat mode
	// Give the user their chat back before the worker starts talking.
	if (!Previous.IsEmpty()) Arch.SwitchChat(Previous);

	for (const TSharedPtr<FSubAgent>& P : Agents)
		if (P.Get() == &A) { ByChat.Add(NewChatId, P); break; }

	A.State = ESubAgentState::Running;
	A.StartedAt = FDateTime::UtcNow();
	UE_LOG(LogUECPCrew, Log, TEXT("Sub-agent %s '%s' started in chat %s (parent=%s, access=%s)"),
		*A.Id, *A.Name, *A.ChatId, *A.ParentChatId, AccessName(A.Access));
	Arch.SendMessageToChat(NewChatId, BuildBrief(A));
}

void FSubAgentManager::PumpQueue(const FString& ParentChatId)
{
	bool bChanged = false;
	for (const TSharedPtr<FSubAgent>& A : Agents)
	{
		if (A->ParentChatId != ParentChatId || A->State != ESubAgentState::Queued) continue;
		if (RunningCount(ParentChatId) >= MaxConcurrent()) break;
		StartAgent(*A);
		bChanged = true;
	}
	if (bChanged) ChangedDelegate.Broadcast();
}

void FSubAgentManager::HandleTurnEnded(const FString& ChatId, bool bSuccess)
{
	const TSharedPtr<FSubAgent>* Found = ByChat.Find(ChatId);
	if (!Found || !Found->IsValid()) return;
	FSubAgent& A = **Found;
	if (A.State != ESubAgentState::Running || A.CollectTicks > 0) return;

	// The final assistant message reaches the stored history a moment after this event fires
	// (seen with ACP agents: reading here returned nothing although the worker had reported).
	// Collect it from the ticker instead, retrying for a few seconds.
	A.Turns++;
	A.bTurnSucceeded = bSuccess;
	A.EndedAt = FDateTime::UtcNow();
	A.CollectTicks = 8;
}

void FSubAgentManager::Finalize(FSubAgent& A)
{
	A.CollectTicks = 0;
	A.State = A.bTurnSucceeded ? ESubAgentState::Done : ESubAgentState::Failed;
	A.bReported = false;
	if (!A.bTurnSucceeded && A.Error.IsEmpty()) A.Error = TEXT("The worker's turn ended with an error.");
	if (A.bTurnSucceeded && A.Result.IsEmpty()) { A.State = ESubAgentState::Failed; A.Error = TEXT("The worker ended without writing a report."); }
	UE_LOG(LogUECPCrew, Log, TEXT("Sub-agent %s finished: %s (%d chars)"), *A.Id, StateName(A.State), A.Result.Len());
}

void FSubAgentManager::MaybeReportToParent(const FString& ParentChatId)
{
	if (ParentChatId.IsEmpty()) return; // external MCP caller: it polls with list_agents / agent_result
	TArray<FSubAgent*> Finished;
	for (const TSharedPtr<FSubAgent>& A : Agents)
	{
		if (A->ParentChatId != ParentChatId) continue;
		if (A->State == ESubAgentState::Queued || A->State == ESubAgentState::Running) return; // one report, when all are in
		if (!A->bReported) Finished.Add(A.Get());
	}
	if (Finished.IsEmpty()) return;

	FString Msg = FString::Printf(TEXT("[SUB-AGENTS REPORT]\nAll %d sub-agent(s) you started have finished. Their reports follow. Check the results that matter (compile, read the asset) before telling the user it is done.\n"), Finished.Num());
	for (FSubAgent* A : Finished)
	{
		A->bReported = true;
		const double Secs = (A->EndedAt - A->StartedAt).GetTotalSeconds();
		Msg += FString::Printf(TEXT("\n=== %s \"%s\" — %s (%.0fs) ===\n"), *A->Id, *A->Name, StateName(A->State), FMath::Max(0.0, Secs));
		if (!A->Error.IsEmpty()) Msg += FString::Printf(TEXT("ERROR: %s\n"), *A->Error);
		const FString Body = A->Result.IsEmpty() ? FString(TEXT("(no report)")) : A->Result;
		Msg += Body.Len() > 4000 ? Body.Left(4000) + TEXT("\n[report truncated — agent_result(agent_id) has the full text]") : Body;
		Msg += TEXT("\n");
	}
	IUECPCoreModule::Get().GetArchitectService().SendMessageToChat(ParentChatId, Msg);
}

bool FSubAgentManager::SendFollowUp(const FString& CallerChatId, const FString& AgentId, const FString& Message, FString& OutError)
{
	const FSubAgent* Seen = Find(CallerChatId, AgentId);
	FSubAgent* A = Seen ? FindMutable(Seen->Id) : nullptr;
	if (!A) { OutError = FString::Printf(TEXT("No sub-agent '%s' in this chat. list_agents shows the ids."), *AgentId); return false; }
	if (A->State == ESubAgentState::Queued) { OutError = TEXT("That sub-agent has not started yet; its task is still queued."); return false; }
	if (A->State == ESubAgentState::Running) { OutError = TEXT("That sub-agent is still working. Wait for its report, or stop_agent first."); return false; }
	if (Message.TrimStartAndEnd().IsEmpty()) { OutError = TEXT("'message' is empty."); return false; }
	if (RunningCount(A->ParentChatId) >= MaxConcurrent()) { OutError = TEXT("Too many sub-agents are running. Wait for one to finish."); return false; }
	A->State = ESubAgentState::Running;
	A->StartedAt = FDateTime::UtcNow();
	A->Error.Reset();
	IUECPCoreModule::Get().GetArchitectService().SendMessageToChat(A->ChatId,
		FString::Printf(TEXT("[COORDINATOR FOLLOW-UP]\n%s\n\nEnd with the same short report format."), *Message.TrimStartAndEnd()));
	ChangedDelegate.Broadcast();
	return true;
}

int32 FSubAgentManager::Stop(const FString& CallerChatId, const FString& AgentId, FString& OutError)
{
	const bool bAll = AgentId.Equals(TEXT("all"), ESearchCase::IgnoreCase);
	int32 Stopped = 0;
	IUECPArchitectService& Arch = IUECPCoreModule::Get().GetArchitectService();
	for (const TSharedPtr<FSubAgent>& A : Agents)
	{
		if (A->ParentChatId != CallerChatId) continue;
		if (!bAll && !(A->Id.Equals(AgentId, ESearchCase::IgnoreCase) || A->ChatId == AgentId)) continue;
		if (A->State != ESubAgentState::Running && A->State != ESubAgentState::Queued) continue;
		if (A->State == ESubAgentState::Running) Arch.StopGenerationForChat(A->ChatId);
		A->State = ESubAgentState::Stopped;
		A->EndedAt = FDateTime::UtcNow();
		A->bReported = true; // the caller stopped it on purpose; no report needed
		++Stopped;
	}
	if (Stopped == 0) OutError = bAll ? FString(TEXT("No sub-agent of this chat is running.")) : FString::Printf(TEXT("No running sub-agent '%s' in this chat."), *AgentId);
	else { PumpQueue(CallerChatId); ChangedDelegate.Broadcast(); }
	return Stopped;
}

bool FSubAgentManager::Tick(float)
{
	if (Agents.IsEmpty()) return true;
	const FDateTime Now = FDateTime::UtcNow();
	const double Limit = TimeoutMinutes() * 60.0;
	TSet<FString> Parents;
	bool bChanged = false;
	for (const TSharedPtr<FSubAgent>& A : Agents)
	{
		Parents.Add(A->ParentChatId);
		if (A->State != ESubAgentState::Running) continue;
		if (A->CollectTicks > 0)
		{
			A->Result = LastAssistantText(IUECPCoreModule::Get().GetArchitectService().GetConversationHistoryForChat(A->ChatId));
			// "Done." is the placeholder the chat shows before the real text lands.
			const bool bPlaceholder = A->Result.TrimStartAndEnd() == TEXT("Done.");
			if ((!A->Result.IsEmpty() && !bPlaceholder) || --A->CollectTicks <= 0)
			{
				if (bPlaceholder) A->Result.Reset();
				Finalize(*A);
				bChanged = true;
			}
			continue;
		}
		if ((Now - A->StartedAt).GetTotalSeconds() < Limit) continue;
		IUECPArchitectService& Arch = IUECPCoreModule::Get().GetArchitectService();
		Arch.StopGenerationForChat(A->ChatId);
		A->Result = LastAssistantText(Arch.GetConversationHistoryForChat(A->ChatId));
		A->State = ESubAgentState::Failed;
		A->Error = FString::Printf(TEXT("Stopped after %d minutes without finishing (SubAgentTimeoutMinutes)."), TimeoutMinutes());
		A->EndedAt = Now;
		bChanged = true;
	}
	for (const FString& P : Parents) PumpQueue(P);
	// Keep the dock's elapsed times moving while anything is running.
	static int32 Beat = 0;
	bool bAnyRunning = false;
	for (const TSharedPtr<FSubAgent>& A : Agents) bAnyRunning |= (A->State == ESubAgentState::Running);
	if (bAnyRunning && !bChanged && (++Beat % 5) == 0) ChangedDelegate.Broadcast();
	if (bChanged)
	{
		for (const FString& P : Parents) PumpQueue(P);
		ChangedDelegate.Broadcast();
		for (const FString& P : Parents) MaybeReportToParent(P);
	}
	return true;
}

bool FSubAgentManager::IsToolAllowed(const FString& ChatId, FName ToolName, FString& OutDenyReason) const
{
	const TSharedPtr<FSubAgent>* Found = ByChat.Find(ChatId);
	if (!Found || !Found->IsValid()) return true;
	const FSubAgent& A = **Found;

	static const TSet<FName> NoNesting = {
		TEXT("spawn_agent"), TEXT("spawn_agents"), TEXT("agent_message"), TEXT("stop_agent"), TEXT("agents"), TEXT("crew"),
		TEXT("ask_user") };
	if (NoNesting.Contains(ToolName))
	{
		OutDenyReason = ToolName == FName(TEXT("ask_user"))
			? TEXT("sub-agents cannot ask the user; decide yourself or report the question as OPEN")
			: TEXT("sub-agents cannot start or manage other agents");
		return false;
	}
	if (A.State != ESubAgentState::Running)
	{
		OutDenyReason = TEXT("this sub-agent was stopped; end your turn");
		return false;
	}
	if (A.Access == ESubAgentAccess::Read && !UECPToolSafety::IsReadOnly(ToolName))
	{
		OutDenyReason = FString::Printf(TEXT("'%s' changes the project and this sub-agent is read-only; report what you would change instead"), *ToolName.ToString());
		return false;
	}
	if (A.Access == ESubAgentAccess::Write && UECPToolSafety::IsDestructive(ToolName))
	{
		OutDenyReason = FString::Printf(TEXT("'%s' is destructive and this sub-agent was started without full access; report it as OPEN for the coordinator"), *ToolName.ToString());
		return false;
	}
	return true;
}

int32 FSubAgentManager::UnattendedAccess(const FString& ChatId) const
{
	const TSharedPtr<FSubAgent>* Found = ByChat.Find(ChatId);
	if (!Found || !Found->IsValid()) return 0;
	return (*Found)->Access == ESubAgentAccess::Read ? 1 : ((*Found)->Access == ESubAgentAccess::Full ? 3 : 2);
}

bool FSubAgentManager::ShouldAutoApproveDestructive(const FString& ChatId) const
{
	const TSharedPtr<FSubAgent>* Found = ByChat.Find(ChatId);
	return Found && Found->IsValid() && (*Found)->Access == ESubAgentAccess::Full;
}

static TSharedRef<FJsonObject> AgentJson(const FSubAgent& A, bool bWithResult)
{
	TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
	O->SetStringField(TEXT("agent_id"), A.Id);
	O->SetStringField(TEXT("name"), A.Name);
	O->SetStringField(TEXT("state"), FSubAgentManager::StateName(A.State));
	O->SetStringField(TEXT("access"), FSubAgentManager::AccessName(A.Access));
	O->SetStringField(TEXT("chat_id"), A.ChatId);
	O->SetStringField(TEXT("parent_chat_id"), A.ParentChatId);
	const FDateTime End = (A.State == ESubAgentState::Running) ? FDateTime::UtcNow() : A.EndedAt;
	if (A.StartedAt.GetTicks() > 0) O->SetNumberField(TEXT("elapsed_s"), FMath::Max(0.0, FMath::RoundToDouble((End - A.StartedAt).GetTotalSeconds())));
	O->SetStringField(TEXT("task"), A.Task.Left(160));
	if (!A.Error.IsEmpty()) O->SetStringField(TEXT("error"), A.Error);
	if (bWithResult) O->SetStringField(TEXT("report"), A.Result);
	else if (!A.Result.IsEmpty()) O->SetStringField(TEXT("report_preview"), A.Result.Left(200));
	return O;
}

FString FSubAgentManager::StateJson() const
{
	TArray<TSharedPtr<FJsonValue>> Arr;
	for (int32 i = Agents.Num() - 1; i >= 0; --i) Arr.Add(MakeShared<FJsonValueObject>(AgentJson(*Agents[i], false)));
	FString Out;
	const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> W = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
	FJsonSerializer::Serialize(Arr, W);
	W->Close();
	return Out;
}

// ════════════════════════════════════════════════════════════════════════════
// Tools — umbrella `agents`
// ════════════════════════════════════════════════════════════════════════════
namespace SubAgentTools
{
namespace
{
	FString ToJsonString(const TSharedRef<FJsonObject>& O)
	{
		FString Out;
		const TSharedRef<TJsonWriter<>> W = TJsonWriterFactory<>::Create(&Out);
		FJsonSerializer::Serialize(O, W);
		W->Close();
		return Out;
	}
	FUECPToolResult Fail(const FString& Msg) { FUECPToolResult R; R.bSuccess = false; R.ErrorMessage = Msg; return R; }
	FUECPToolResult Ok(const TSharedRef<FJsonObject>& O) { FUECPToolResult R; R.bSuccess = true; R.ResultJson = ToJsonString(O); return R; }
	FString Str(const TSharedPtr<FJsonObject>& A, const TCHAR* K) { FString V; if (A.IsValid()) A->TryGetStringField(K, V); return V; }

	const TCHAR* AfterSpawnHint = TEXT("The workers run in the background. You can keep doing your own part, but do not redo theirs. When all of them finish you receive one [SUB-AGENTS REPORT] message automatically, so you may simply end your turn and wait. Use list_agents to peek and stop_agent to cancel.");

	FUECPToolResult HandleSpawn(const TSharedPtr<FJsonObject>& Args)
	{
		const FString Caller = UECPCallerContext::ReadCallerChatId(Args);
		FSubAgent A; FString Err;
		if (!FSubAgentManager::Get().Spawn(Caller, Str(Args, TEXT("name")), Str(Args, TEXT("task")), Str(Args, TEXT("access")), A, Err))
			return Fail(Err);
		TSharedRef<FJsonObject> Out = AgentJson(A, false);
		Out->SetStringField(TEXT("next"), AfterSpawnHint);
		return Ok(Out);
	}

	FUECPToolResult HandleSpawnMany(const TSharedPtr<FJsonObject>& Args)
	{
		const TArray<TSharedPtr<FJsonValue>>* Items = nullptr;
		if (!Args.IsValid() || !Args->TryGetArrayField(TEXT("agents"), Items) || !Items || Items->Num() == 0)
			return Fail(TEXT("Provide agents=[{task, name?, access?}, ...]. Each task must be independent of the others: no shared assets, no ordering between them."));
		const FString Caller = UECPCallerContext::ReadCallerChatId(Args);
		TArray<TSharedPtr<FJsonValue>> Started, Refused;
		for (const TSharedPtr<FJsonValue>& V : *Items)
		{
			const TSharedPtr<FJsonObject> Item = V.IsValid() ? V->AsObject() : nullptr;
			if (!Item.IsValid()) continue;
			FSubAgent A; FString Err;
			if (FSubAgentManager::Get().Spawn(Caller, Str(Item, TEXT("name")), Str(Item, TEXT("task")), Str(Item, TEXT("access")), A, Err))
				Started.Add(MakeShared<FJsonValueObject>(AgentJson(A, false)));
			else
			{
				TSharedRef<FJsonObject> R = MakeShared<FJsonObject>();
				R->SetStringField(TEXT("name"), Str(Item, TEXT("name")));
				R->SetStringField(TEXT("error"), Err);
				Refused.Add(MakeShared<FJsonValueObject>(R));
			}
		}
		if (Started.IsEmpty()) return Fail(Refused.Num() ? Refused[0]->AsObject()->GetStringField(TEXT("error")) : FString(TEXT("Nothing to start.")));
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		Out->SetArrayField(TEXT("started"), Started);
		if (Refused.Num()) Out->SetArrayField(TEXT("refused"), Refused);
		Out->SetStringField(TEXT("next"), AfterSpawnHint);
		return Ok(Out);
	}

	FUECPToolResult HandleList(const TSharedPtr<FJsonObject>& Args)
	{
		const FString Caller = UECPCallerContext::ReadCallerChatId(Args);
		TArray<TSharedPtr<FJsonValue>> Arr;
		int32 Active = 0;
		for (const FSubAgent& A : FSubAgentManager::Get().ListFor(Caller))
		{
			if (A.State == ESubAgentState::Running || A.State == ESubAgentState::Queued) ++Active;
			Arr.Add(MakeShared<FJsonValueObject>(AgentJson(A, false)));
		}
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		Out->SetNumberField(TEXT("count"), Arr.Num());
		Out->SetNumberField(TEXT("still_working"), Active);
		Out->SetArrayField(TEXT("agents"), Arr);
		return Ok(Out);
	}

	FUECPToolResult HandleResult(const TSharedPtr<FJsonObject>& Args)
	{
		const FString Caller = UECPCallerContext::ReadCallerChatId(Args);
		const FString Id = Str(Args, TEXT("agent_id"));
		const FSubAgent* A = FSubAgentManager::Get().Find(Caller, Id);
		if (!A) return Fail(FString::Printf(TEXT("No sub-agent '%s' in this chat. list_agents shows the ids."), *Id));
		return Ok(AgentJson(*A, true));
	}

	FUECPToolResult HandleMessage(const TSharedPtr<FJsonObject>& Args)
	{
		FString Err;
		const FString Id = Str(Args, TEXT("agent_id"));
		if (!FSubAgentManager::Get().SendFollowUp(UECPCallerContext::ReadCallerChatId(Args), Id, Str(Args, TEXT("message")), Err))
			return Fail(Err);
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("agent_id"), Id);
		Out->SetStringField(TEXT("state"), TEXT("running"));
		Out->SetStringField(TEXT("next"), TEXT("The worker kept its context and is working on the follow-up. You get a new [SUB-AGENTS REPORT] when it finishes."));
		return Ok(Out);
	}

	FUECPToolResult HandleStop(const TSharedPtr<FJsonObject>& Args)
	{
		FString Err;
		FString Id = Str(Args, TEXT("agent_id"));
		if (Id.IsEmpty()) Id = TEXT("all");
		const int32 N = FSubAgentManager::Get().Stop(UECPCallerContext::ReadCallerChatId(Args), Id, Err);
		if (N == 0) return Fail(Err);
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		Out->SetNumberField(TEXT("stopped"), N);
		Out->SetStringField(TEXT("note"), TEXT("Whatever a stopped worker already changed stays changed."));
		return Ok(Out);
	}

	const TCHAR* GTools[] = { TEXT("spawn_agent"), TEXT("spawn_agents"), TEXT("list_agents"), TEXT("agent_result"), TEXT("agent_message"), TEXT("stop_agent") };
}

	void RegisterAll(IUECPToolDispatcher& D)
	{
		FSubAgentManager::Get().Initialize();
		D.RegisterHandler(TEXT("spawn_agent"),   HandleSpawn);
		D.RegisterHandler(TEXT("spawn_agents"),  HandleSpawnMany);
		D.RegisterHandler(TEXT("list_agents"),   HandleList);
		D.RegisterHandler(TEXT("agent_result"),  HandleResult);
		D.RegisterHandler(TEXT("agent_message"), HandleMessage);
		D.RegisterHandler(TEXT("stop_agent"),    HandleStop);

		const FName U(TEXT("agents"));
		const auto Meta = [&D, &U](const TCHAR* Action, const TCHAR* Summary, const TCHAR* Params)
		{ D.RegisterToolMetadata({ FName(Action), U, FString(Summary), FString(Params) }); };
		Meta(TEXT("spawn_agent"), TEXT("Start ONE background sub-agent in its own session to do a self-contained task while you keep working. It knows nothing about this chat: the task must carry the goal, the asset paths, what 'done' means and what to verify."), TEXT("task, name?, access?=write (read|write|full)"));
		Meta(TEXT("spawn_agents"), TEXT("Start SEVERAL sub-agents at once, each in its own session, running in parallel (extra ones queue). Use for independent pieces of one job: different assets, no ordering between them."), TEXT("agents=[{task, name?, access?}]"));
		Meta(TEXT("list_agents"), TEXT("The sub-agents this chat started: state (queued|running|done|failed|stopped), elapsed time, report preview."), TEXT(""));
		Meta(TEXT("agent_result"), TEXT("Full report of one sub-agent."), TEXT("agent_id"));
		Meta(TEXT("agent_message"), TEXT("Send a follow-up to a finished sub-agent. It keeps its context, so use this to fix or extend its work instead of starting a new one."), TEXT("agent_id, message"));
		Meta(TEXT("stop_agent"), TEXT("Stop one sub-agent, or all of this chat's (agent_id='all')."), TEXT("agent_id?=all"));

		using UECPToolSafety::RegisterToolSafety;
		RegisterToolSafety(TEXT("list_agents"),   EUECPToolSafety::Read);
		RegisterToolSafety(TEXT("agent_result"),  EUECPToolSafety::Read);
		RegisterToolSafety(TEXT("spawn_agent"),   EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("spawn_agents"),  EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("agent_message"), EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("stop_agent"),    EUECPToolSafety::Write);
	}

	void UnregisterAll(IUECPToolDispatcher& D)
	{
		for (const TCHAR* N : GTools) D.UnregisterHandler(FName(N));
		FSubAgentManager::Get().Shutdown();
	}
}
}
