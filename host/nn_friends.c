/* nn::friends: an offline console with no friend invitations. */
#include "hos.h"

uint64_t hos_sys_alloc(uint64_t size, uint64_t align);   /* hos_mem.c */
void hos_system_event_init(uint64_t key, int autoclear);  /* nn_os_sync.c */

/* GetFriendInvitationNotificationEvent() -> os::SystemEventType*: an event that is never signalled */
HLE(_ZN2nn7friends36GetFriendInvitationNotificationEventEv) {
    static uint64_t ev;
    if (!ev) {
        ev = hos_sys_alloc(0x100, 0x10);
        hos_system_event_init(ev, 0);
    }
    RET(ev);
}

/* TryPopFriendInvitationNotificationInfo(Uid*, u64*, void*, size) -> bool: none pending */
HLE(_ZN2nn7friends38TryPopFriendInvitationNotificationInfoEPNS_7account3UidEPmPvm) { RET(0); }

/* GetPlayHistoryRegistrationKey(PlayHistoryRegistrationKey*, const Uid&, bool) -> Result:
   zeroed 64-byte key, ResultSuccess (matches Lichii IFriendService stub). */
HLE(_ZN2nn7friends29GetPlayHistoryRegistrationKeyEPNS0_26PlayHistoryRegistrationKeyERKNS_7account3UidEb) {
    if (ARG(0)) memset(GP(ARG(0)), 0, 0x40);
    RET(0);
}

/* AddPlayHistory(const Uid&, const PlayHistoryRegistrationKey&, const InAppScreenName&, const InAppScreenName&) -> Result */
HLE(_ZN2nn7friends14AddPlayHistoryERKNS_7account3UidERKNS0_26PlayHistoryRegistrationKeyERKNS0_15InAppScreenNameESA_) {
    RET(0);
}

/* ShowUserDetailInfo(...) -> Result */
HLE(_ZN2nn7friends18ShowUserDetailInfoERKNS_7account3UidERKNS1_23NetworkServiceAccountIdERKNS0_15InAppScreenNameESA_) {
    RET(0);
}

/* StartFriendInvitation(...) -> Result */
HLE(_ZN2nn7friends21StartFriendInvitationERKNS_7account3UidEiRKNS0_35FriendInvitationGameModeDescriptionEPKvm) {
    RET(0);
}
