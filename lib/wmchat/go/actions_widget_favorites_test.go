package main

import (
	"os"
	"path/filepath"
	"testing"

	"go.mau.fi/whatsmeow"
	"go.mau.fi/whatsmeow/appstate"
	"go.mau.fi/whatsmeow/proto/waSyncAction"
	"go.mau.fi/whatsmeow/store"
	"go.mau.fi/whatsmeow/types"
	"go.mau.fi/whatsmeow/types/events"
	"google.golang.org/protobuf/proto"
)

func TestWidgetFavoritesSync(t *testing.T) {
	const conn = -942
	dir := t.TempDir()
	client := &whatsmeow.Client{Store: &store.Device{LIDs: &receiptLIDStore{
		pn: types.NewJID("15550000001", types.DefaultUserServer),
	}}}
	mx.Lock()
	paths[conn] = dir
	clients[conn] = client
	mx.Unlock()
	t.Cleanup(func() {
		mx.Lock()
		delete(paths, conn)
		delete(clients, conn)
		mx.Unlock()
	})

	handler := &WmEventHandler{connId: conn, favorites: &widgetFavorites{}}
	send := func(timestamp int64, jid string) {
		handler.HandleEvent(&events.AppState{
			Index: []string{appstate.IndexFavorites},
			SyncActionValue: &waSyncAction.SyncActionValue{
				Timestamp: proto.Int64(timestamp),
				FavoritesAction: &waSyncAction.FavoritesAction{
					Favorites: []*waSyncAction.FavoritesAction_Favorite{{ID: proto.String(jid)}},
				},
			},
		})
	}
	check := func(want string) {
		t.Helper()
		actual, err := os.ReadFile(filepath.Join(dir, widgetFavoritesFile))
		if err != nil || string(actual) != want {
			t.Fatalf("favorite snapshot mismatch: got %q, want %q, error %v", actual, want, err)
		}
	}

	send(20, "12345@lid")
	check("12345@lid\n15550000001@s.whatsapp.net")
	send(19, "old@g.us")
	check("12345@lid\n15550000001@s.whatsapp.net")
	send(21, "1-2@g.us")
	check("1-2@g.us")
	handler.HandleEvent(&events.AppState{Index: []string{appstate.IndexFavorites}})
	check("")
}
