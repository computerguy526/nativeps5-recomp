package emitter

import "ps4-recomp/pkg/elfloader"

// libSceUlt (user-level threads): runtimes, waiting-queue resource pools and mutexes
// (pkg/runtime/modules/libSceUlt). Bound by the NID of the system module's export name only, so the
// name without the leading underscore of a Create (not an export of the module) does not bind.
// NPS5_ULT gates the behaviour at run time (nps5_ult.h).
var ultShims = []struct{ Export, Shim string }{
	{"sceUltUlthreadRuntimeGetWorkAreaSize", "shim_nps5_ult_runtime_get_work_area_size"},
	{"_sceUltUlthreadRuntimeCreate", "shim_nps5_ult_runtime_create"},
	{"sceUltUlthreadRuntimeDestroy", "shim_nps5_ult_runtime_destroy"},
	{"sceUltWaitingQueueResourcePoolGetWorkAreaSize", "shim_nps5_ult_wqpool_get_work_area_size"},
	{"_sceUltWaitingQueueResourcePoolCreate", "shim_nps5_ult_wqpool_create"},
	{"sceUltWaitingQueueResourcePoolDestroy", "shim_nps5_ult_wqpool_destroy"},
	{"_sceUltMutexCreate", "shim_nps5_ult_mutex_create"},
	{"sceUltMutexDestroy", "shim_nps5_ult_mutex_destroy"},
	{"sceUltMutexLock", "shim_nps5_ult_mutex_lock"},
	{"sceUltMutexTryLock", "shim_nps5_ult_mutex_trylock"},
	{"sceUltMutexUnlock", "shim_nps5_ult_mutex_unlock"},
}

func init() {
	for _, s := range ultShims {
		CanonicalShims[elfloader.CalculateNID(s.Export)] = s.Shim
	}
}
