// Axivor AI — UE 5.9 Studio tools (AI animation setup/generation, Fab Agent API).
#pragma once

#include "CoreMinimal.h"

class IUECPToolDispatcher;

namespace UECPUE59Studio
{
	void Register(IUECPToolDispatcher& D);
	void Unregister(IUECPToolDispatcher& D);
}
