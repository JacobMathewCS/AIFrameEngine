#include "resident_texture_run.h"
#include "resident_frame_job.h"
#include "resident_presentation_pool.h"
#include "resident_job_mailbox.h"
#include "resident_retirement_queue.h"
#include "resident_shutdown.h"
#include "resident_display_frame.h"
#include <type_traits>

static_assert(!std::is_copy_constructible_v<ResidentTextureRun>);
static_assert(!std::is_copy_constructible_v<GpuResidentRun>);
static_assert(!std::is_copy_constructible_v<FiniteFields>);
static_assert(!std::is_move_constructible_v<TextureHandoff>);
static_assert(!std::is_copy_constructible_v<ResidentFrameJob>);
static_assert(!std::is_move_constructible_v<ResidentFrameJob>);
static_assert(!std::is_move_constructible_v<ResidentPresentationPool>);
static_assert(!std::is_copy_constructible_v<ResidentPresentationLease>);
static_assert(!std::is_move_constructible_v<ResidentJobMailbox>);
static_assert(!std::is_move_constructible_v<ResidentRetirementQueue>);
static_assert(!std::is_move_constructible_v<ResidentWorker>);
static_assert(!std::is_move_constructible_v<ResidentShutdown>);
static_assert(std::is_copy_constructible_v<ResidentDisplayFrame>);
static_assert(!std::is_copy_constructible_v<ResidentAdmissionBudget>);
static_assert(!std::is_move_constructible_v<ResidentAdmissionBudget::Reservation>);