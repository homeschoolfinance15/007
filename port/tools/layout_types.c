/* Compiled with -g only so port/tools/gen_layouts.py can read struct
   layouts from the debug info. Not linked into the game. */
#include <ultra64.h>
#include "bondtypes.h"
#include "bondconstants.h"

#define V(T) T v_##T;
#define VS(T) struct T vs_##T;
V(PropDefHeaderRecord)
VS(GuardRecord) VS(DoorRecord) VS(GlobalDoorScaleRecord) VS(ObjectRecord)
VS(TintedGlassRecord) VS(KeyRecord) VS(CCTVRecord) VS(WeaponObjRecord)
VS(MonitorObjRecord) VS(MultiMonitorObjRecord) VS(AutogunRecord) VS(LinkRecord)
V(GuardAttributeRecord) VS(MultiAmmoCrateRecord) VS(BodyArmourRecord)
VS(TagObjectRecord) VS(RenameObjectRecord) VS(objective_entry)
VS(criteria_picture) VS(criteria_roomentered) VS(criteria_deposit)
VS(setup_objective_text) VS(LockDoorRecord) VS(VehichleRecord)
VS(AircraftRecord) VS(TankRecord) VS(CutsceneRecord) VS(SafeObjectRecord)
PROPDEF_TYPE v_propdef_type;
V(SetupIntroEmpty) V(SetupIntroSpawn) VS(SetupIntroItem) VS(SetupIntroAmmo)
VS(SetupIntroSwirl) VS(SetupIntroAnim) VS(SetupIntroCuff) V(SetupIntroCamera)
VS(SetupIntroWatch) VS(SetupIntroCredits)
V(PadRecord) V(BoundPadRecord) V(waypoint) V(waygroup) V(PathRecord) V(AIListRecord)
V(stagesetup) V(pname)
