package main

import (
	"context"
	"errors"

	"go.mau.fi/whatsmeow/store"
	"go.mau.fi/whatsmeow/types"
)

// Use the phone JID for presence history when the store knows it, matching
// the private-chat ID convention. Preserve the LID for older cached chats.
func presenceIdentities(ctx context.Context, lids store.LIDStore, jid types.JID) (user, alias types.JID) {
	jid = jid.ToNonAD()
	if lids != nil {
		switch jid.Server {
		case types.HiddenUserServer:
			if pn, err := lids.GetPNForLID(ctx, jid); err == nil && pn.User != "" && pn.Server == types.DefaultUserServer {
				return pn.ToNonAD(), jid
			}
		case types.DefaultUserServer:
			if lid, err := lids.GetLIDForPN(ctx, jid); err == nil && lid.User != "" && lid.Server == types.HiddenUserServer {
				return jid, lid.ToNonAD()
			}
		}
	}
	return jid, types.EmptyJID
}

func subscribeUserPresence(ctx context.Context, lids store.LIDStore, jid types.JID,
	subscribe func(context.Context, types.JID) error) error {
	user, alias := presenceIdentities(ctx, lids, jid)
	err := subscribe(ctx, user)
	if alias.IsEmpty() {
		return err
	}
	// A successful write does not acknowledge a subscription or report which
	// address the server will use. Subscribe to both known addresses.
	aliasErr := subscribe(ctx, alias)
	if err == nil || aliasErr == nil {
		return nil
	}
	return errors.Join(err, aliasErr)
}
