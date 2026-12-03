// Axivor AI — UE 5.9 "Studio" tools: AI animation (Kimodo / AnimGen Offline) setup + generation,
// and the Fab Agent API. Everything engine-side is reached by reflection, the Toolset Registry or
// UI commands, so this module never hard-links the experimental plugins and loads fine while they
// are disabled.
//
// Umbrella `animgen`
//   animgen_status        — hardware, plugins, Python packages, model cache, token, verdict + next steps
//   animgen_setup         — enable the plugins and apply the settings recommended for this machine
//   animgen_configure     — change Kimodo placement / precision / idle unload
//   animgen_generate_all  — run "Generate All Animations" on the Sequencer that is open
// Umbrella `fab`
//   fab_search, fab_details, fab_my_library, fab_install, fab_sign_in — the engine's Fab toolset
//
// The Hugging Face token is deliberately NOT a tool parameter: it is typed by the user in the
// Axivor Studio window (or Editor Preferences > Plugins > Kimodo) and never passes through a model.

#include "UECPUE59Studio.h"

#include "UECPCoreModule.h"
#include "Services/IUECPToolDispatcher.h"
#include "Services/UECPToolSafety.h"

#include "ToolsetRegistry/ToolsetRegistry.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "UObject/UnrealType.h"
#include "UObject/Class.h"
#include "RHI.h"
#include "RHIGlobals.h"
#include "Editor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "LevelSequence.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/Commands/UICommandInfo.h"

namespace
{
	using namespace UE::ToolsetRegistry;

	FString ToJson(const TSharedRef<FJsonObject>& Obj)
	{
		FString Out;
		const TSharedRef<TJsonWriter<>> W = TJsonWriterFactory<>::Create(&Out);
		FJsonSerializer::Serialize(Obj, W);
		W->Close();
		return Out;
	}
	FString ArgStr(const TSharedPtr<FJsonObject>& A, const TCHAR* K, const FString& D = FString())
	{
		FString V; if (A.IsValid() && A->TryGetStringField(K, V)) return V; return D;
	}
	FUECPToolResult Fail(const FString& Msg) { FUECPToolResult R; R.bSuccess = false; R.ErrorMessage = Msg; return R; }
	FUECPToolResult Ok(const TSharedRef<FJsonObject>& O) { FUECPToolResult R; R.bSuccess = true; R.ResultJson = ToJson(O); return R; }

	bool IsPluginEnabled(const TCHAR* Name)
	{
		const TSharedPtr<IPlugin> P = IPluginManager::Get().FindPlugin(Name);
		return P.IsValid() && P->IsEnabled();
	}
	bool IsPluginPresent(const TCHAR* Name)
	{
		return IPluginManager::Get().FindPlugin(Name).IsValid();
	}

	// Plugins the Kimodo text-to-motion pipeline needs. Kimodo pulls the rest in as dependencies,
	// but listing them keeps the status readable.
	const TCHAR* GAnimGenPlugins[] = { TEXT("Kimodo"), TEXT("AnimGenOffline"), TEXT("PythonMLPackages"), TEXT("PythonScriptPlugin") };

	// ── Kimodo settings by reflection ────────────────────────────────────────
	UObject* KimodoSettings()
	{
		UClass* Cls = FindObject<UClass>(nullptr, TEXT("/Script/Kimodo.KimodoSettings"));
		return Cls ? Cls->GetDefaultObject() : nullptr;
	}

	FString GetEnumProp(UObject* Obj, const TCHAR* Name)
	{
		if (!Obj) return FString();
		if (const FEnumProperty* P = CastField<FEnumProperty>(Obj->GetClass()->FindPropertyByName(Name)))
		{
			const int64 V = P->GetUnderlyingProperty()->GetSignedIntPropertyValue(P->ContainerPtrToValuePtr<void>(Obj));
			return P->GetEnum()->GetNameStringByValue(V);
		}
		return FString();
	}
	bool SetEnumProp(UObject* Obj, const TCHAR* Name, const FString& Value)
	{
		if (!Obj) return false;
		const FEnumProperty* P = CastField<FEnumProperty>(Obj->GetClass()->FindPropertyByName(Name));
		if (!P) return false;
		const int64 V = P->GetEnum()->GetValueByNameString(Value);
		if (V == INDEX_NONE) return false;
		P->GetUnderlyingProperty()->SetIntPropertyValue(P->ContainerPtrToValuePtr<void>(Obj), V);
		return true;
	}
	bool GetBoolProp(UObject* Obj, const TCHAR* Name, bool Default)
	{
		if (!Obj) return Default;
		const FBoolProperty* P = CastField<FBoolProperty>(Obj->GetClass()->FindPropertyByName(Name));
		return P ? P->GetPropertyValue_InContainer(Obj) : Default;
	}
	int32 GetIntProp(UObject* Obj, const TCHAR* Name, int32 Default)
	{
		if (!Obj) return Default;
		const FIntProperty* P = CastField<FIntProperty>(Obj->GetClass()->FindPropertyByName(Name));
		return P ? P->GetPropertyValue_InContainer(Obj) : Default;
	}

	// Where the Hugging Face token can come from. Reports only WHERE it was found, never the value.
	FString FindTokenSource()
	{
		if (UObject* S = KimodoSettings())
		{
			if (const FStrProperty* P = CastField<FStrProperty>(S->GetClass()->FindPropertyByName(TEXT("HuggingFaceToken"))))
			{
				if (!P->GetPropertyValue_InContainer(S).TrimStartAndEnd().IsEmpty()) return TEXT("kimodo_settings");
			}
		}
		if (!FPlatformMisc::GetEnvironmentVariable(TEXT("HF_TOKEN")).IsEmpty()) return TEXT("HF_TOKEN_env");
		const FString Home = FPlatformMisc::GetEnvironmentVariable(TEXT("USERPROFILE")).IsEmpty()
			? FPlatformMisc::GetEnvironmentVariable(TEXT("HOME")) : FPlatformMisc::GetEnvironmentVariable(TEXT("USERPROFILE"));
		if (!Home.IsEmpty() && IFileManager::Get().FileExists(*FPaths::Combine(Home, TEXT(".cache/huggingface/token")))) return TEXT("huggingface_cache");
		return FString();
	}

	FString HuggingFaceHubDir()
	{
		FString Dir = FPlatformMisc::GetEnvironmentVariable(TEXT("HF_HOME"));
		if (!Dir.IsEmpty()) return FPaths::Combine(Dir, TEXT("hub"));
		const FString Home = FPlatformMisc::GetEnvironmentVariable(TEXT("USERPROFILE")).IsEmpty()
			? FPlatformMisc::GetEnvironmentVariable(TEXT("HOME")) : FPlatformMisc::GetEnvironmentVariable(TEXT("USERPROFILE"));
		return FPaths::Combine(Home, TEXT(".cache/huggingface/hub"));
	}

	bool HubHasModel(const TCHAR* Needle)
	{
		TArray<FString> Dirs;
		IFileManager::Get().FindFiles(Dirs, *FPaths::Combine(HuggingFaceHubDir(), TEXT("models--*")), false, true);
		for (const FString& D : Dirs) if (D.Contains(Needle, ESearchCase::IgnoreCase)) return true;
		return false;
	}

	bool TorchInstalled()
	{
		// Engine pip installs land in <Project>/Intermediate/PipInstall.
		const FString Site = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("PipInstall/Lib/site-packages"));
		return IFileManager::Get().DirectoryExists(*FPaths::Combine(Site, TEXT("torch")));
	}

	struct FHardware
	{
		FString Gpu;
		bool bNvidia = false;
		bool bRtx50 = false;
		double VramGB = 0.0;
		double RamGB = 0.0;
		double DiskFreeGB = 0.0;
	};

	FHardware ReadHardware()
	{
		FHardware H;
		H.Gpu = GRHIAdapterName;
		H.bNvidia = (GRHIVendorId == 0x10DE) || H.Gpu.Contains(TEXT("NVIDIA"), ESearchCase::IgnoreCase);
		// "RTX 50xx" / "RTX 5060 Ti": Blackwell cards need a newer CUDA build of PyTorch than the engine pins.
		for (const TCHAR* N : { TEXT("RTX 50"), TEXT("RTX 5050"), TEXT("RTX 5060"), TEXT("RTX 5070"), TEXT("RTX 5080"), TEXT("RTX 5090") })
			if (H.Gpu.Contains(N, ESearchCase::IgnoreCase)) { H.bRtx50 = true; break; }
		FTextureMemoryStats Stats;
		RHIGetTextureMemoryStats(Stats);
		if (Stats.DedicatedVideoMemory > 0) H.VramGB = (double)Stats.DedicatedVideoMemory / (1024.0 * 1024.0 * 1024.0);
		H.RamGB = (double)FPlatformMemory::GetConstants().TotalPhysicalGB;
		uint64 Total = 0, Free = 0;
		if (FPlatformMisc::GetDiskTotalAndFreeSpace(HuggingFaceHubDir(), Total, Free) || FPlatformMisc::GetDiskTotalAndFreeSpace(FPaths::ProjectDir(), Total, Free))
			H.DiskFreeGB = (double)Free / (1024.0 * 1024.0 * 1024.0);
		return H;
	}

	// Kimodo settings recommended for a machine. Figures follow Epic's tooltips: the diffusion model
	// is ~1 GB, the 8B text encoder ~6 GB in NF4 and ~16 GB at full precision.
	struct FRecommendation
	{
		FString ModelPlacement;        // Gpu | Cpu
		FString TextEncoderPlacement;  // Gpu | SystemRam | Cpu
		FString TextEncoderPrecision;  // Nf4 | Full
		FString Speed;                 // seconds | slower | minutes
		FString Why;
	};

	FRecommendation Recommend(const FHardware& H)
	{
		FRecommendation R;
		R.TextEncoderPrecision = TEXT("Nf4");
		if (!H.bNvidia)
		{
			R.ModelPlacement = TEXT("Cpu"); R.TextEncoderPlacement = TEXT("Cpu"); R.Speed = TEXT("minutes");
			R.Why = TEXT("No NVIDIA (CUDA) GPU was found, so everything runs on the CPU. It works, but each generation takes minutes.");
		}
		else if (H.VramGB >= 22.0)
		{
			R.ModelPlacement = TEXT("Gpu"); R.TextEncoderPlacement = TEXT("Gpu"); R.TextEncoderPrecision = TEXT("Full"); R.Speed = TEXT("seconds");
			R.Why = TEXT("Enough VRAM to keep the full-precision text encoder on the GPU.");
		}
		else if (H.VramGB >= 11.0)
		{
			R.ModelPlacement = TEXT("Gpu"); R.TextEncoderPlacement = TEXT("Gpu"); R.Speed = TEXT("seconds");
			R.Why = TEXT("The 4-bit text encoder (~6 GB) and the diffusion model (~1 GB) both fit in VRAM.");
		}
		else if (H.VramGB >= 7.0)
		{
			R.ModelPlacement = TEXT("Gpu"); R.TextEncoderPlacement = TEXT("SystemRam"); R.Speed = TEXT("slower");
			R.Why = TEXT("VRAM is tight: the text encoder waits in system RAM and visits the GPU only to encode a new description.");
		}
		else
		{
			R.ModelPlacement = TEXT("Gpu"); R.TextEncoderPlacement = TEXT("Cpu"); R.Speed = TEXT("slower");
			R.Why = TEXT("Little VRAM: only the ~1 GB diffusion model uses the GPU; descriptions are encoded on the CPU.");
		}
		return R;
	}

	TSharedRef<FJsonObject> StepJson(const TCHAR* Id, const TCHAR* Title, const TCHAR* State, const FString& Detail, const TCHAR* Action = TEXT(""))
	{
		TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetStringField(TEXT("id"), Id);
		O->SetStringField(TEXT("title"), Title);
		O->SetStringField(TEXT("state"), State);   // done | todo | warn | blocked
		O->SetStringField(TEXT("detail"), Detail);
		if (*Action) O->SetStringField(TEXT("action"), Action);
		return O;
	}

	// ═════════════════════════════════════════════════════════════════════════
	// animgen_status
	// ═════════════════════════════════════════════════════════════════════════
	FUECPToolResult HandleAnimGenStatus(const TSharedPtr<FJsonObject>&)
	{
		const FHardware H = ReadHardware();
		const FRecommendation Rec = Recommend(H);

		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();

		TSharedRef<FJsonObject> Hw = MakeShared<FJsonObject>();
		Hw->SetStringField(TEXT("gpu"), H.Gpu);
		Hw->SetBoolField(TEXT("nvidia_cuda"), H.bNvidia);
		Hw->SetNumberField(TEXT("vram_gb"), FMath::RoundToDouble(H.VramGB * 10.0) / 10.0);
		Hw->SetNumberField(TEXT("ram_gb"), H.RamGB);
		Hw->SetNumberField(TEXT("disk_free_gb"), FMath::RoundToDouble(H.DiskFreeGB));
		Out->SetObjectField(TEXT("hardware"), Hw);

		TSharedRef<FJsonObject> Plugins = MakeShared<FJsonObject>();
		bool bAllPresent = true, bAllEnabled = true;
		for (const TCHAR* N : GAnimGenPlugins)
		{
			const bool bPresent = IsPluginPresent(N), bEnabled = IsPluginEnabled(N);
			bAllPresent &= bPresent; bAllEnabled &= bEnabled;
			Plugins->SetStringField(N, !bPresent ? TEXT("missing") : (bEnabled ? TEXT("enabled") : TEXT("disabled")));
		}
		Out->SetObjectField(TEXT("plugins"), Plugins);

		const bool bTorch = TorchInstalled();
		const FString TokenSource = FindTokenSource();
		const bool bKimodoModel = HubHasModel(TEXT("Kimodo"));
		const bool bTextEncoder = HubHasModel(TEXT("Llama-3")) || HubHasModel(TEXT("llama"));

		UObject* S = KimodoSettings();
		TSharedRef<FJsonObject> Settings = MakeShared<FJsonObject>();
		Settings->SetBoolField(TEXT("available"), S != nullptr);
		if (S)
		{
			Settings->SetStringField(TEXT("model_placement"), GetEnumProp(S, TEXT("ModelPlacement")));
			Settings->SetStringField(TEXT("text_encoder_placement"), GetEnumProp(S, TEXT("TextEncoderPlacement")));
			Settings->SetStringField(TEXT("text_encoder_precision"), GetEnumProp(S, TEXT("TextEncoderPrecision")));
			Settings->SetBoolField(TEXT("unload_when_idle"), GetBoolProp(S, TEXT("bUnloadModelWhenIdle"), true));
			Settings->SetNumberField(TEXT("idle_unload_minutes"), GetIntProp(S, TEXT("IdleUnloadMinutes"), 15));
		}
		Out->SetObjectField(TEXT("settings"), Settings);

		TSharedRef<FJsonObject> RecJ = MakeShared<FJsonObject>();
		RecJ->SetStringField(TEXT("model_placement"), Rec.ModelPlacement);
		RecJ->SetStringField(TEXT("text_encoder_placement"), Rec.TextEncoderPlacement);
		RecJ->SetStringField(TEXT("text_encoder_precision"), Rec.TextEncoderPrecision);
		RecJ->SetStringField(TEXT("expected_speed"), Rec.Speed);
		RecJ->SetStringField(TEXT("why"), Rec.Why);
		Out->SetObjectField(TEXT("recommended"), RecJ);

		// Ordered checklist: this IS a sequence, each step needs the one before it.
		TArray<TSharedPtr<FJsonValue>> Steps;
		TArray<TSharedPtr<FJsonValue>> Warnings;
		TArray<TSharedPtr<FJsonValue>> WarningCodes; // stable ids so a UI can localise them
		auto Warn = [&Warnings](const FString& W) { Warnings.Add(MakeShared<FJsonValueString>(W)); };
		auto Code = [&WarningCodes](const TCHAR* C) { WarningCodes.Add(MakeShared<FJsonValueString>(C)); };

		{
			FString D = FString::Printf(TEXT("%s, %.0f GB VRAM, %.0f GB RAM, %.0f GB free on disk. %s"),
				H.Gpu.IsEmpty() ? TEXT("Unknown GPU") : *H.Gpu, H.VramGB, H.RamGB, H.DiskFreeGB, *Rec.Why);
			const TCHAR* State = TEXT("done");
			if (!H.bNvidia) { State = TEXT("warn"); Code(TEXT("no_cuda")); }
			if (H.RamGB < 16.0) { State = TEXT("warn"); Code(TEXT("low_ram")); Warn(TEXT("Less than 16 GB of RAM: the text encoder may not fit. 32 GB is the comfortable amount.")); }
			if (H.DiskFreeGB > 0.0 && H.DiskFreeGB < 30.0) { State = TEXT("warn"); Code(TEXT("low_disk")); Warn(TEXT("Less than 30 GB free: PyTorch (~5 GB) plus the models (~20 GB) may not fit.")); }
			if (H.bRtx50)
			{
				State = TEXT("warn");
				Code(TEXT("rtx50_torch"));
				Warn(TEXT("RTX 50-series GPU: the engine installs PyTorch 2.5.1 built for CUDA 12.4, and these cards are generally supported only from PyTorch 2.7 (CUDA 12.8). If the first generation fails with a CUDA capability error, switch Kimodo Model Placement to CPU or wait for an engine update. Unverified on this machine."));
			}
			Steps.Add(MakeShared<FJsonValueObject>(StepJson(TEXT("hardware"), TEXT("Check this computer"), State, D)));
		}
		{
			const TCHAR* State = !bAllPresent ? TEXT("blocked") : (bAllEnabled ? TEXT("done") : TEXT("todo"));
			const FString D = !bAllPresent ? FString(TEXT("This engine build does not ship the Kimodo plugins (they come with Unreal 5.9)."))
				: (bAllEnabled ? FString(TEXT("Kimodo, AnimGen Offline and the Python ML packages are enabled."))
				               : FString(TEXT("Kimodo and AnimGen Offline are off. Turning them on needs an editor restart.")));
			Steps.Add(MakeShared<FJsonValueObject>(StepJson(TEXT("plugins"), TEXT("Turn on the animation plugins"), State, D, bAllEnabled ? TEXT("") : TEXT("animgen_setup"))));
		}
		{
			const TCHAR* State = bTorch ? TEXT("done") : (bAllEnabled ? TEXT("warn") : TEXT("todo"));
			const FString D = bTorch ? FString(TEXT("PyTorch is installed in this project."))
				: (bAllEnabled ? FString(TEXT("PyTorch is not installed yet. The editor installs it (about 5 GB) the next time it starts with the plugins on; watch the Output Log for 'PipInstall'."))
				               : FString(TEXT("The editor downloads PyTorch (about 5 GB) on the first start after the plugins are on.")));
			Steps.Add(MakeShared<FJsonValueObject>(StepJson(TEXT("packages"), TEXT("Install the Python packages"), State, D)));
		}
		{
			const bool bHas = !TokenSource.IsEmpty();
			const FString D = bHas ? FString::Printf(TEXT("A Hugging Face token was found (%s)."), *TokenSource)
				: FString(TEXT("Kimodo's text encoder is Meta Llama 3 8B, which Hugging Face gates. Request access to meta-llama/Meta-Llama-3-8B-Instruct, create a read token, and paste it in the Axivor Studio window."));
			Steps.Add(MakeShared<FJsonValueObject>(StepJson(TEXT("token"), TEXT("Connect Hugging Face"), bHas ? TEXT("done") : TEXT("todo"), D, bHas ? TEXT("") : TEXT("open_studio"))));
		}
		{
			const bool bHas = bKimodoModel && bTextEncoder;
			const FString D = bHas ? FString(TEXT("The Kimodo model and the text encoder are already downloaded."))
				: FString(TEXT("The models (about 20 GB) download on the first generation and are reused afterwards."));
			Steps.Add(MakeShared<FJsonValueObject>(StepJson(TEXT("models"), TEXT("Download the models"), bHas ? TEXT("done") : TEXT("todo"), D)));
		}
		{
			const bool bSettingsMatch = S && GetEnumProp(S, TEXT("ModelPlacement")) == Rec.ModelPlacement
				&& GetEnumProp(S, TEXT("TextEncoderPlacement")) == Rec.TextEncoderPlacement
				&& GetEnumProp(S, TEXT("TextEncoderPrecision")) == Rec.TextEncoderPrecision;
			const TCHAR* State = !S ? TEXT("todo") : (bSettingsMatch ? TEXT("done") : TEXT("warn"));
			const FString D = !S ? FString(TEXT("Applied automatically once the plugins are loaded."))
				: (bSettingsMatch ? FString(TEXT("Kimodo is using the settings recommended for this computer."))
				                  : FString(TEXT("Kimodo's settings differ from what this computer handles best.")));
			Steps.Add(MakeShared<FJsonValueObject>(StepJson(TEXT("tuning"), TEXT("Tune for this computer"), State, D, (S && !bSettingsMatch) ? TEXT("animgen_setup") : TEXT(""))));
		}
		Out->SetArrayField(TEXT("steps"), Steps);
		Out->SetArrayField(TEXT("warnings"), Warnings);
		Out->SetArrayField(TEXT("warning_codes"), WarningCodes);
		Out->SetStringField(TEXT("token_source"), TokenSource);
		Out->SetBoolField(TEXT("torch_installed"), bTorch);
		Out->SetBoolField(TEXT("models_downloaded"), bKimodoModel && bTextEncoder);

		const bool bReady = bAllEnabled && bTorch && !TokenSource.IsEmpty() && S != nullptr;
		Out->SetBoolField(TEXT("ready"), bReady);
		Out->SetStringField(TEXT("summary"), bReady
			? FString::Printf(TEXT("Ready. Expect %s per generation on this computer."), *Rec.Speed)
			: FString(TEXT("Not ready yet: finish the steps marked todo, in order.")));
		Out->SetStringField(TEXT("how_to_generate"),
			TEXT("In Sequencer: add the character, add an Animation Mixer track, then 'Generated Animation' on a layer, write the description, and run animgen_generate_all (or Ctrl+Alt+R). Details: get_tool_docs(category='animgen')."));
		return Ok(Out);
	}

	bool ApplyKimodoSettings(const FString& Model, const FString& Encoder, const FString& Precision, TArray<FString>& OutApplied, FString& OutErr)
	{
		UObject* S = KimodoSettings();
		if (!S) { OutErr = TEXT("Kimodo is not loaded yet. Enable the plugins and restart the editor first."); return false; }
		if (!Model.IsEmpty())     { if (!SetEnumProp(S, TEXT("ModelPlacement"), Model)) { OutErr = TEXT("model_placement must be Gpu or Cpu."); return false; } OutApplied.Add(TEXT("model_placement=") + Model); }
		if (!Encoder.IsEmpty())   { if (!SetEnumProp(S, TEXT("TextEncoderPlacement"), Encoder)) { OutErr = TEXT("text_encoder_placement must be Gpu, SystemRam or Cpu."); return false; } OutApplied.Add(TEXT("text_encoder_placement=") + Encoder); }
		if (!Precision.IsEmpty()) { if (!SetEnumProp(S, TEXT("TextEncoderPrecision"), Precision)) { OutErr = TEXT("text_encoder_precision must be Nf4 or Full."); return false; } OutApplied.Add(TEXT("text_encoder_precision=") + Precision); }
		S->SaveConfig();
		return true;
	}

	// ═════════════════════════════════════════════════════════════════════════
	// animgen_setup — enable plugins + apply recommended settings
	// ═════════════════════════════════════════════════════════════════════════
	FUECPToolResult HandleAnimGenSetup(const TSharedPtr<FJsonObject>&)
	{
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Enabled;
		bool bChanged = false;
		for (const TCHAR* N : GAnimGenPlugins)
		{
			if (!IsPluginPresent(N)) return Fail(FString::Printf(TEXT("Plugin '%s' is not part of this engine build. Kimodo ships with Unreal Engine 5.9."), N));
			if (IsPluginEnabled(N)) continue;
			FText Reason;
			if (!IProjectManager::Get().SetPluginEnabled(N, true, Reason))
				return Fail(FString::Printf(TEXT("Could not enable '%s': %s"), N, *Reason.ToString()));
			Enabled.Add(MakeShared<FJsonValueString>(N));
			bChanged = true;
		}
		if (bChanged)
		{
			FText SaveFail;
			if (!IProjectManager::Get().SaveCurrentProjectToDisk(SaveFail))
				return Fail(FString::Printf(TEXT("Plugins were enabled but the .uproject could not be saved: %s"), *SaveFail.ToString()));
		}
		Out->SetArrayField(TEXT("plugins_enabled_now"), Enabled);
		Out->SetBoolField(TEXT("restart_required"), bChanged);

		const FRecommendation Rec = Recommend(ReadHardware());
		TArray<FString> Applied; FString Err;
		if (ApplyKimodoSettings(Rec.ModelPlacement, Rec.TextEncoderPlacement, Rec.TextEncoderPrecision, Applied, Err))
		{
			TArray<TSharedPtr<FJsonValue>> A; for (const FString& S : Applied) A.Add(MakeShared<FJsonValueString>(S));
			Out->SetArrayField(TEXT("settings_applied"), A);
		}
		else
		{
			Out->SetStringField(TEXT("settings_pending"), TEXT("Recommended settings are applied after the restart: run animgen_setup again once the editor is back."));
		}
		Out->SetStringField(TEXT("message"), bChanged
			? TEXT("Plugins enabled in the .uproject. Restart the editor: on that start it downloads PyTorch (about 5 GB), which can take several minutes with the editor apparently idle.")
			: TEXT("Plugins were already on; settings tuned for this computer."));
		return Ok(Out);
	}

	FUECPToolResult HandleAnimGenConfigure(const TSharedPtr<FJsonObject>& Args)
	{
		TArray<FString> Applied; FString Err;
		if (!ApplyKimodoSettings(ArgStr(Args, TEXT("model_placement")), ArgStr(Args, TEXT("text_encoder_placement")), ArgStr(Args, TEXT("text_encoder_precision")), Applied, Err))
			return Fail(Err);
		UObject* S = KimodoSettings();
		bool bIdle = false; double Minutes = 0;
		if (Args.IsValid() && Args->TryGetBoolField(TEXT("unload_when_idle"), bIdle))
		{
			if (const FBoolProperty* P = CastField<FBoolProperty>(S->GetClass()->FindPropertyByName(TEXT("bUnloadModelWhenIdle")))) { P->SetPropertyValue_InContainer(S, bIdle); Applied.Add(FString::Printf(TEXT("unload_when_idle=%s"), bIdle ? TEXT("true") : TEXT("false"))); }
		}
		if (Args.IsValid() && Args->TryGetNumberField(TEXT("idle_unload_minutes"), Minutes) && Minutes >= 1)
		{
			if (const FIntProperty* P = CastField<FIntProperty>(S->GetClass()->FindPropertyByName(TEXT("IdleUnloadMinutes")))) { P->SetPropertyValue_InContainer(S, (int32)Minutes); Applied.Add(FString::Printf(TEXT("idle_unload_minutes=%d"), (int32)Minutes)); }
		}
		S->SaveConfig();
		if (Applied.IsEmpty()) return Fail(TEXT("Nothing to change. Pass model_placement (Gpu|Cpu), text_encoder_placement (Gpu|SystemRam|Cpu), text_encoder_precision (Nf4|Full), unload_when_idle or idle_unload_minutes."));
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> A; for (const FString& X : Applied) A.Add(MakeShared<FJsonValueString>(X));
		Out->SetArrayField(TEXT("applied"), A);
		Out->SetStringField(TEXT("note"), TEXT("Kimodo restarts its worker with the new settings on the next generation."));
		return Ok(Out);
	}

	// ═════════════════════════════════════════════════════════════════════════
	// animgen_generate_all — Sequencer command "Generate All Animations"
	// ═════════════════════════════════════════════════════════════════════════
	FUECPToolResult HandleAnimGenGenerateAll(const TSharedPtr<FJsonObject>&)
	{
		if (!IsPluginEnabled(TEXT("AnimGenOffline")) || !IsPluginEnabled(TEXT("Kimodo")))
			return Fail(TEXT("AI animation is not set up: Kimodo / AnimGen Offline are disabled. Run animgen_status and follow its steps."));
		if (FindTokenSource().IsEmpty())
			return Fail(TEXT("No Hugging Face token: the first generation cannot download the text encoder. Ask the user to add it in the Axivor Studio window (Settings > Studio)."));

		const TSharedPtr<FUICommandInfo> Command = FInputBindingManager::Get().FindCommandInContext(TEXT("AnimGenOffline"), TEXT("GenerateAllAnimations"));
		if (!Command.IsValid()) return Fail(TEXT("The 'Generate All Animations' command is not registered. Is AnimGen Offline loaded?"));

		UAssetEditorSubsystem* Editors = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
		if (!Editors) return Fail(TEXT("Editor not available."));
		TSharedPtr<ISequencer> Sequencer;
		FString SequenceName;
		for (UObject* Asset : Editors->GetAllEditedAssets())
		{
			if (!Cast<ULevelSequence>(Asset)) continue;
			if (IAssetEditorInstance* Instance = Editors->FindEditorForAsset(Asset, false))
			{
				ILevelSequenceEditorToolkit* Toolkit = static_cast<ILevelSequenceEditorToolkit*>(Instance);
				Sequencer = Toolkit->GetSequencer();
				SequenceName = Asset->GetPathName();
				if (Sequencer.IsValid()) break;
			}
		}
		if (!Sequencer.IsValid()) return Fail(TEXT("No Level Sequence is open in Sequencer. Open the sequence that has the Generated Animation sections first."));

		const TSharedPtr<FUICommandList> Bindings = Sequencer->GetCommandBindings();
		if (!Bindings.IsValid() || !Bindings->CanExecuteAction(Command.ToSharedRef()))
			return Fail(TEXT("Nothing to generate: the open sequence has no outdated Generated Animation section (or a generation is already running)."));
		Bindings->ExecuteAction(Command.ToSharedRef());

		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("sequence"), SequenceName);
		Out->SetStringField(TEXT("status"), TEXT("started"));
		Out->SetStringField(TEXT("message"), TEXT("Generation started for every outdated Generated Animation section. It runs in the background and shows progress in a notification; the first run also downloads the models (~20 GB). This tool does not wait for it: tell the user it is running instead of claiming it finished."));
		return Ok(Out);
	}

	// ═════════════════════════════════════════════════════════════════════════
	// Fab Agent API — thin, named wrappers over the engine's Fab toolset
	// ═════════════════════════════════════════════════════════════════════════
	bool FindFabToolset(FString& OutToolset)
	{
		FToolsetRegistry* Reg = FToolsetRegistry::Get();
		if (!Reg) return false;
		bool bFound = false;
		Reg->ForEachToolset([&](const FString& Name, const FToolset& T)
		{
			if (bFound) return;
			for (const FString& Tool : T.ListToolNames())
			{
				if (Tool.EndsWith(TEXT(".SearchFabListings"))) { OutToolset = Name; bFound = true; return; }
			}
		});
		return bFound;
	}

	// Copies the listed args (snake_case in, PascalCase out) and calls the Fab tool through the engine bridge.
	FUECPToolResult CallFab(const TCHAR* Tool, const TSharedPtr<FJsonObject>& Args, std::initializer_list<TPair<const TCHAR*, const TCHAR*>> Map)
	{
		FString Toolset;
		if (!FindFabToolset(Toolset))
			return Fail(TEXT("The Fab Agent API is not available: enable the 'Fab' and 'Toolset Registry' plugins (ue59_enable_preset preset='agents') and restart the editor."));
		if (!IUECPCoreModule::IsAvailable()) return Fail(TEXT("Core unavailable."));
		IUECPToolDispatcher& D = IUECPCoreModule::Get().GetToolDispatcher();
		if (!D.IsRegistered(TEXT("engine_call_tool"))) return Fail(TEXT("The 'engine' extension (native toolsets) is disabled; enable it in Settings > Extensions."));

		TSharedRef<FJsonObject> Input = MakeShared<FJsonObject>();
		for (const TPair<const TCHAR*, const TCHAR*>& KV : Map)
		{
			if (Args.IsValid() && Args->HasField(KV.Key)) Input->SetField(KV.Value, Args->TryGetField(KV.Key));
		}
		TSharedRef<FJsonObject> Call = MakeShared<FJsonObject>();
		Call->SetStringField(TEXT("toolset"), Toolset);
		Call->SetStringField(TEXT("tool"), Tool);
		Call->SetObjectField(TEXT("input"), Input);
		// Fab answers over the network on a later editor tick. Waiting here would only freeze the
		// editor (the handler runs on the game thread), so hand back a ticket for fab_result.
		Call->SetNumberField(TEXT("wait_ms"), 0);
		FUECPToolResult R = D.ExecuteFromArgs(TEXT("engine_call_tool"), Call);
		if (!R.bSuccess) return R;
		TSharedPtr<FJsonObject> Parsed;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(R.ResultJson);
		FString JobId;
		if (FJsonSerializer::Deserialize(Reader, Parsed) && Parsed.IsValid() && Parsed->TryGetStringField(TEXT("job_id"), JobId))
		{
			TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
			Out->SetStringField(TEXT("status"), TEXT("pending"));
			Out->SetStringField(TEXT("job_id"), JobId);
			Out->SetStringField(TEXT("next"), TEXT("Call fab_result(job_id) to read the answer. It usually arrives within a few seconds; if it is still pending, call fab_result again."));
			return Ok(Out);
		}
		return R; // answered synchronously
	}

	// fab_result(job_id): the answer of a pending fab_* call, with Fab's JSON unwrapped.
	FUECPToolResult HandleFabResult(const TSharedPtr<FJsonObject>& A)
	{
		const FString JobId = ArgStr(A, TEXT("job_id"));
		if (JobId.IsEmpty()) return Fail(TEXT("job_id is required (returned by fab_search, fab_details, fab_my_library, fab_install or fab_sign_in)."));
		IUECPToolDispatcher& D = IUECPCoreModule::Get().GetToolDispatcher();
		TSharedRef<FJsonObject> Call = MakeShared<FJsonObject>();
		Call->SetStringField(TEXT("job_id"), JobId);
		FUECPToolResult R = D.ExecuteFromArgs(TEXT("engine_call_tool_result"), Call);
		if (!R.bSuccess) return R;
		TSharedPtr<FJsonObject> Parsed;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(R.ResultJson);
		if (!FJsonSerializer::Deserialize(Reader, Parsed) || !Parsed.IsValid()) return R;
		FString Status;
		if (Parsed->TryGetStringField(TEXT("status"), Status) && Status == TEXT("pending"))
		{
			TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
			Out->SetStringField(TEXT("status"), TEXT("pending"));
			Out->SetStringField(TEXT("job_id"), JobId);
			Out->SetStringField(TEXT("next"), TEXT("Not ready yet. Call fab_result again in a moment."));
			return Ok(Out);
		}
		bool bOk = true;
		Parsed->TryGetBoolField(TEXT("ok"), bOk);
		if (!bOk)
		{
			FString Err; Parsed->TryGetStringField(TEXT("error"), Err);
			return Fail(Err.IsEmpty() ? FString(TEXT("Fab reported an error.")) : Err);
		}
		// Engine results arrive as { result: { returnValue: "<json text>" } }.
		const TSharedPtr<FJsonObject>* ResultObj = nullptr;
		FString Inner;
		if (Parsed->TryGetObjectField(TEXT("result"), ResultObj) && ResultObj && (*ResultObj)->TryGetStringField(TEXT("returnValue"), Inner) && !Inner.IsEmpty())
		{
			FUECPToolResult Out; Out.bSuccess = true; Out.ResultJson = Inner; return Out;
		}
		return R;
	}

	FUECPToolResult HandleFabSearch(const TSharedPtr<FJsonObject>& A)
	{
		return CallFab(TEXT("SearchFabListings"), A, { {TEXT("keywords"), TEXT("Keywords")}, {TEXT("sort_by"), TEXT("SortBy")}, {TEXT("free_only"), TEXT("bFreeOnly")},
			{TEXT("asset_formats"), TEXT("AssetFormats")}, {TEXT("count"), TEXT("Count")}, {TEXT("cursor"), TEXT("Cursor")} });
	}
	FUECPToolResult HandleFabDetails(const TSharedPtr<FJsonObject>& A)
	{
		if (ArgStr(A, TEXT("listing_id")).IsEmpty()) return Fail(TEXT("listing_id is required (from fab_search or fab_my_library)."));
		return CallFab(TEXT("GetFabListingDetails"), A, { {TEXT("listing_id"), TEXT("ListingId")} });
	}
	FUECPToolResult HandleFabMyLibrary(const TSharedPtr<FJsonObject>& A)
	{
		return CallFab(TEXT("SearchFabMyLibrary"), A, { {TEXT("keywords"), TEXT("Keywords")}, {TEXT("asset_formats"), TEXT("AssetFormats")}, {TEXT("sort_by"), TEXT("SortBy")},
			{TEXT("count"), TEXT("Count")}, {TEXT("cursor"), TEXT("Cursor")}, {TEXT("listing_types"), TEXT("ListingTypes")} });
	}
	FUECPToolResult HandleFabInstall(const TSharedPtr<FJsonObject>& A)
	{
		if (ArgStr(A, TEXT("listing_id")).IsEmpty() || ArgStr(A, TEXT("asset_format")).IsEmpty())
			return Fail(TEXT("listing_id and asset_format are required; copy them (and engine_version / distribution_method) from one installOption of a fab_search or fab_my_library result."));
		return CallFab(TEXT("InstallFabListing"), A, { {TEXT("listing_id"), TEXT("ListingId")}, {TEXT("asset_format"), TEXT("AssetFormat")}, {TEXT("engine_version"), TEXT("EngineVersion")},
			{TEXT("distribution_method"), TEXT("DistributionMethod")}, {TEXT("title"), TEXT("Title")}, {TEXT("file_id"), TEXT("FileId")} });
	}
	FUECPToolResult HandleFabSignIn(const TSharedPtr<FJsonObject>& A)
	{
		return CallFab(TEXT("FabSignIn"), A, {});
	}

	const TCHAR* GStudioTools[] = {
		TEXT("animgen_status"), TEXT("animgen_setup"), TEXT("animgen_configure"), TEXT("animgen_generate_all"),
		TEXT("fab_search"), TEXT("fab_details"), TEXT("fab_my_library"), TEXT("fab_install"), TEXT("fab_sign_in"), TEXT("fab_result") };
}

namespace UECPUE59Studio
{
	void Register(IUECPToolDispatcher& D)
	{
		D.RegisterHandler(TEXT("animgen_status"),       HandleAnimGenStatus);
		D.RegisterHandler(TEXT("animgen_setup"),        HandleAnimGenSetup);
		D.RegisterHandler(TEXT("animgen_configure"),    HandleAnimGenConfigure);
		D.RegisterHandler(TEXT("animgen_generate_all"), HandleAnimGenGenerateAll);
		D.RegisterHandler(TEXT("fab_search"),     HandleFabSearch);
		D.RegisterHandler(TEXT("fab_details"),    HandleFabDetails);
		D.RegisterHandler(TEXT("fab_my_library"), HandleFabMyLibrary);
		D.RegisterHandler(TEXT("fab_install"),    HandleFabInstall);
		D.RegisterHandler(TEXT("fab_sign_in"),    HandleFabSignIn);
		D.RegisterHandler(TEXT("fab_result"),     HandleFabResult);

		{
			const FName U(TEXT("animgen"));
			const auto Meta = [&D, &U](const TCHAR* Action, const TCHAR* Summary, const TCHAR* Params)
			{ D.RegisterToolMetadata({ FName(Action), U, FString(Summary), FString(Params) }); };
			Meta(TEXT("animgen_status"), TEXT("AI animation (Kimodo text-to-motion, UE 5.9) readiness: GPU/VRAM/RAM/disk, plugins, PyTorch, Hugging Face token (presence only), models, settings, ordered setup steps and warnings. Call this first."), TEXT(""));
			Meta(TEXT("animgen_setup"), TEXT("Enable Kimodo + AnimGen Offline + Python ML packages in the .uproject and apply the Kimodo settings recommended for this computer (restart required; first start downloads PyTorch ~5 GB)."), TEXT(""));
			Meta(TEXT("animgen_configure"), TEXT("Change Kimodo settings: where the model and the text encoder run, encoder precision, idle unload."), TEXT("model_placement?=Gpu|Cpu, text_encoder_placement?=Gpu|SystemRam|Cpu, text_encoder_precision?=Nf4|Full, unload_when_idle?, idle_unload_minutes?"));
			Meta(TEXT("animgen_generate_all"), TEXT("Start 'Generate All Animations' on the Level Sequence open in Sequencer: generates every outdated Generated Animation section in the background. Does not wait for completion."), TEXT(""));
		}
		{
			const FName U(TEXT("fab"));
			const auto Meta = [&D, &U](const TCHAR* Action, const TCHAR* Summary, const TCHAR* Params)
			{ D.RegisterToolMetadata({ FName(Action), U, FString(Summary), FString(Params) }); };
			Meta(TEXT("fab_search"), TEXT("Search the Fab marketplace (UE 5.9 Fab Agent API). Returns listings with listingId, title, seller, fabUrl, free, licenses, installOptions."), TEXT("keywords?, free_only?, sort_by?=relevance|newest|rating|title|last-updated, asset_formats?, count?=12, cursor?"));
			Meta(TEXT("fab_details"), TEXT("Full details of one Fab listing: description, tags, licenses and prices, rating."), TEXT("listing_id"));
			Meta(TEXT("fab_my_library"), TEXT("List or search what the signed-in user already owns on Fab."), TEXT("keywords?, listing_types?, asset_formats?, sort_by?, count?=12, cursor?"));
			Meta(TEXT("fab_install"), TEXT("Install a Fab asset the user owns, or a free one, into this project (download runs in the background; licence acceptance happens in Fab's own flow). Cannot buy paid assets."), TEXT("listing_id, asset_format, engine_version?, distribution_method?, title?, file_id?"));
			Meta(TEXT("fab_result"), TEXT("Read the answer of a fab_* call. Every fab tool returns {status:'pending', job_id}; call this with that job_id (again if still pending)."), TEXT("job_id"));
			Meta(TEXT("fab_sign_in"), TEXT("Open the Epic account sign-in in the user's browser. Only when another fab tool reports nobody is signed in."), TEXT(""));
		}

		using UECPToolSafety::RegisterToolSafety;
		RegisterToolSafety(TEXT("animgen_status"),       EUECPToolSafety::Read);
		RegisterToolSafety(TEXT("animgen_setup"),        EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("animgen_configure"),    EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("animgen_generate_all"), EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("fab_search"),     EUECPToolSafety::Read);
		RegisterToolSafety(TEXT("fab_details"),    EUECPToolSafety::Read);
		RegisterToolSafety(TEXT("fab_my_library"), EUECPToolSafety::Read);
		RegisterToolSafety(TEXT("fab_install"),    EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("fab_sign_in"),    EUECPToolSafety::Write);
		RegisterToolSafety(TEXT("fab_result"),     EUECPToolSafety::Read);
	}

	void Unregister(IUECPToolDispatcher& D)
	{
		for (const TCHAR* N : GStudioTools) D.UnregisterHandler(FName(N));
	}
}
