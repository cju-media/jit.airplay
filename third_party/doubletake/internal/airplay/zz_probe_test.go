package airplay

// LOCAL ADDITION for jit.airplay -- probe helper, not part of upstream.
// Dumps /info's supportedFormats + relevant feature bits for a list of hosts,
// to establish empirically which signal distinguishes a mirroring-capable
// receiver (Apple TV) from an audio-only one (HomePod/Sonos).

import (
	"context"
	"os"
	"strings"
	"testing"
	"time"

	"howett.net/plist"
)

func TestProbeReceivers(t *testing.T) {
	hosts := os.Getenv("PROBE_HOSTS")
	if hosts == "" {
		t.Skip("set PROBE_HOSTS=host1,host2 to probe receivers")
	}
	for _, host := range strings.Split(hosts, ",") {
		host = strings.TrimSpace(host)
		if host == "" {
			continue
		}
		func() {
			ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
			defer cancel()

			c := NewAirPlayClient(host, 7000)
			if err := c.Connect(ctx); err != nil {
				t.Logf("%s: connect failed: %v", host, err)
				return
			}
			defer c.Close()

			raw, err := c.httpRequest("GET", "/info", "application/x-apple-binary-plist", nil)
			if err != nil {
				t.Logf("%s: /info failed: %v", host, err)
				return
			}
			var m map[string]interface{}
			if _, err := plist.Unmarshal(raw, &m); err != nil {
				t.Logf("%s: plist decode failed: %v", host, err)
				return
			}

			var feats uint64
			switch v := m["features"].(type) {
			case uint64:
				feats = v
			case int64:
				feats = uint64(v)
			}

			t.Logf("--- %s: model=%v name=%v", host, m["model"], m["name"])
			t.Logf("    features=0x%016X  bit7=%d bit25=%d",
				feats, (feats>>7)&1, (feats>>25)&1)
			t.Logf("    supportedFormats=%v", m["supportedFormats"])
			t.Logf("    hasUDPMirroringSupport=%v canRecordScreenStream=%v",
				m["hasUDPMirroringSupport"], m["canRecordScreenStream"])
		}()
	}
}
