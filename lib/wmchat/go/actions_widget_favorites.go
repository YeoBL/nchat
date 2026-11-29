package main

import (
	"context"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"

	"go.mau.fi/whatsmeow"
	"go.mau.fi/whatsmeow/appstate"
	"go.mau.fi/whatsmeow/types"
	"go.mau.fi/whatsmeow/types/events"
)

type widgetFavorites struct {
	bootstrap     sync.Once
	mu            sync.Mutex
	lastTimestamp int64
}

const widgetFavoritesFile = "widget-favorites"

func (handler *WmEventHandler) loadWidgetFavorites() {
	if handler.favorites == nil {
		return
	}
	handler.favorites.bootstrap.Do(func() {
		dir := GetPath(handler.connId)
		client := GetClient(handler.connId)
		if dir == "" || client == nil {
			return
		}
		if _, err := os.Stat(filepath.Join(dir, widgetFavoritesFile)); !os.IsNotExist(err) {
			return
		}
		// The previous client did not retain this list. Request one standard
		// app-state snapshot for the collection that contains Favorites.
		go func() {
			ctx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
			defer cancel()
			if err := client.FetchAppState(ctx, appstate.WAPatchRegularHigh, true, false); err != nil {
				LOG_WARNING("widget favorites snapshot unavailable")
				return
			}
			handler.favorites.mu.Lock()
			defer handler.favorites.mu.Unlock()
			if dir != GetPath(handler.connId) {
				return
			}
			if _, err := os.Stat(filepath.Join(dir, widgetFavoritesFile)); os.IsNotExist(err) {
				saveWidgetFavorites(dir, nil)
			}
		}()
	})
}

func (handler *WmEventHandler) handleWidgetFavorites(event *events.AppState) {
	if handler.favorites == nil {
		return
	}
	client := GetClient(handler.connId)
	dir := GetPath(handler.connId)
	if client == nil || dir == "" {
		return
	}
	var ids []string
	for _, favorite := range event.SyncActionValue.GetFavoritesAction().GetFavorites() {
		ids = append(ids, favorite.GetID())
	}
	handler.favorites.mu.Lock()
	defer handler.favorites.mu.Unlock()
	timestamp := event.SyncActionValue.GetTimestamp()
	if timestamp > 0 && timestamp < handler.favorites.lastTimestamp {
		return
	}
	if saveWidgetFavorites(dir, favoriteChatIDs(client, ids)) && timestamp > 0 {
		handler.favorites.lastTimestamp = timestamp
	}
}

func favoriteChatIDs(client *whatsmeow.Client, favorites []string) []string {
	ids := make(map[string]bool)
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	for _, raw := range favorites {
		jid, err := types.ParseJID(raw)
		if err != nil || jid.User == "" || strings.ContainsAny(raw, "\r\n") {
			continue
		}
		var alias types.JID
		switch jid.Server {
		case types.HiddenUserServer:
			alias, _ = client.Store.LIDs.GetPNForLID(ctx, jid)
		case types.DefaultUserServer:
			alias, _ = client.Store.LIDs.GetLIDForPN(ctx, jid)
		case types.GroupServer:
		default:
			continue
		}
		ids[StrFromJid(jid)] = true
		if !alias.IsEmpty() {
			ids[StrFromJid(alias)] = true
		}
	}
	result := make([]string, 0, len(ids))
	for id := range ids {
		result = append(result, id)
	}
	sort.Strings(result)
	return result
}

func saveWidgetFavorites(dir string, ids []string) bool {
	file, err := os.CreateTemp(dir, ".widget-favorites-*")
	if err != nil {
		LOG_WARNING("cannot create widget favorites file")
		return false
	}
	defer os.Remove(file.Name())
	_, err = file.WriteString(strings.Join(ids, "\n"))
	closeErr := file.Close()
	if err != nil || closeErr != nil || os.Rename(file.Name(), filepath.Join(dir, widgetFavoritesFile)) != nil {
		LOG_WARNING("cannot publish widget favorites file")
		return false
	}
	return true
}
