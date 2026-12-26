package main

import (
	"context"
	"errors"
	"math"
	"os"
	"slices"
	"testing"
	"time"

	"go.mau.fi/whatsmeow"
	"go.mau.fi/whatsmeow/store"
	"go.mau.fi/whatsmeow/types"
	"go.mau.fi/whatsmeow/types/events"
)

type presenceLIDStore struct {
	store.NoopStore
	pn, lid types.JID
}

func (s *presenceLIDStore) GetLIDForPN(_ context.Context, pn types.JID) (types.JID, error) {
	if pn == s.pn {
		return s.lid, nil
	}
	return types.EmptyJID, nil
}

func (s *presenceLIDStore) GetPNForLID(_ context.Context, lid types.JID) (types.JID, error) {
	if lid == s.lid {
		return s.pn, nil
	}
	return types.EmptyJID, nil
}

func TestSubscribeUserPresenceAddresses(t *testing.T) {
	pn := types.NewJID("15550000001", types.DefaultUserServer)
	lid := types.NewJID("90001", types.HiddenUserServer)
	unknown := types.NewJID("90002", types.HiddenUserServer)
	storeErr := errors.New("mapping unavailable")
	writeErr := errors.New("subscription write failed")
	for _, fixture := range []struct {
		name       string
		jid        types.JID
		store      store.LIDStore
		fail, want []types.JID
		wantErr    error
	}{
		{"known phone", pn, &presenceLIDStore{pn: pn, lid: lid}, nil, []types.JID{pn, lid}, nil},
		{"known LID with device", types.NewADJID(lid.User, types.LIDDomain, 2), &presenceLIDStore{pn: pn, lid: lid}, nil, []types.JID{pn, lid}, nil},
		{"LID only", unknown, &presenceLIDStore{pn: pn, lid: lid}, nil, []types.JID{unknown}, nil},
		{"missing mapping", lid, &store.NoopStore{Error: storeErr}, nil, []types.JID{lid}, nil},
		{"PN write fails", pn, &presenceLIDStore{pn: pn, lid: lid}, []types.JID{pn}, []types.JID{pn, lid}, nil},
		{"LID write fails", lid, &presenceLIDStore{pn: pn, lid: lid}, []types.JID{lid}, []types.JID{pn, lid}, nil},
		{"both writes fail", lid, &presenceLIDStore{pn: pn, lid: lid}, []types.JID{pn, lid}, []types.JID{pn, lid}, writeErr},
	} {
		t.Run(fixture.name, func(t *testing.T) {
			var called []types.JID
			err := subscribeUserPresence(context.Background(), fixture.store, fixture.jid, func(_ context.Context, jid types.JID) error {
				called = append(called, jid)
				if slices.Contains(fixture.fail, jid) {
					return writeErr
				}
				return nil
			})
			if !slices.Equal(called, fixture.want) || !errors.Is(err, fixture.wantErr) {
				t.Fatalf("subscribed %v, error %v; want %v, %v", called, err, fixture.want, fixture.wantErr)
			}
		})
	}
}

func TestPresenceSuppliedTimestampsAndAliases(t *testing.T) {
	const connID = -802
	self := types.NewJID("15550001", types.DefaultUserServer)
	peer := types.NewJID("15550002", types.DefaultUserServer)
	alias := types.NewJID("90001", types.HiddenUserServer)
	unknown := types.NewJID("90002", types.HiddenUserServer)
	client := &whatsmeow.Client{Store: &store.Device{ID: &self, LIDs: &presenceLIDStore{pn: peer, lid: alias}}}
	clients[connID] = client
	t.Cleanup(func() { delete(clients, connID) })
	const supplied = 1793872800
	for _, fixture := range []struct {
		from                 types.JID
		offline              bool
		seen                 time.Time
		wantOnline, wantSeen int
	}{
		{peer, true, time.Unix(supplied, 0), 0, supplied},
		{alias, true, time.Unix(supplied, 0), 0, supplied},
		{unknown, true, time.Unix(supplied, 0), 0, supplied},
		{peer, false, time.Time{}, 1, 0},
		{peer, false, time.Unix(supplied, 0), 1, 0},
		{peer, true, time.Time{}, 0, 0}, // Hidden/unknown must stay unknown.
		{peer, true, time.Unix(0, 0), 0, 0},
		{peer, true, time.Unix(-1, 0), 0, 0},
		{peer, true, time.Unix(math.MaxInt32+1, 0), 0, 0}, // C int boundary.
	} {
		calls := 0
		handler := &WmEventHandler{connId: connID, notifyStatus: func(id int, user, alternate string, online, seen int) {
			calls++
			wantUser, wantAlias := peer.String(), alias.String()
			if fixture.from == unknown {
				wantUser, wantAlias = unknown.String(), ""
			}
			if id != connID || user != wantUser || alternate != wantAlias || online != fixture.wantOnline || seen != fixture.wantSeen {
				t.Fatalf("presence mapped incorrectly: %d %s %s %d %d", id, user, alternate, online, seen)
			}
		}}
		handler.HandlePresence(&events.Presence{From: fixture.from, Unavailable: fixture.offline, LastSeen: fixture.seen})
		if calls != 1 {
			t.Fatal("presence not forwarded exactly once")
		}
	}
	handler := &WmEventHandler{connId: connID, notifyStatus: func(int, string, string, int, int) { t.Fatal("non-contact presence forwarded") }}
	handler.HandlePresence(nil)
	for _, from := range []types.JID{types.EmptyJID, types.NewJID("123", types.GroupServer), types.StatusBroadcastJID, types.NewJID("123", types.NewsletterServer)} {
		handler.HandlePresence(&events.Presence{From: from})
	}
}

func TestPresenceAnnounceWriteFailure(t *testing.T) {
	if os.Getenv("NCHAT_TEST_NATIVE_LOGS") != "1" {
		t.Skip("run utils/test-whatsapp-group-names.sh for native callback stubs")
	}

	const connID = -803
	client := whatsmeow.NewClient(&store.Device{PushName: "Offline fixture"}, nil)
	clients[connID] = client
	t.Cleanup(func() { delete(clients, connID) })

	// A client with a push name but no socket reaches the actual SendPresence
	// call. Its write failure must reach the C++ SetStatusNotify.
	if result := WmSendStatus(connID, 1); result != -1 {
		t.Fatalf("availability write on disconnected client returned %d, want -1", result)
	}
}
