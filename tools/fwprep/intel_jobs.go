// SPDX-License-Identifier: GPL-3.0-or-later

// Apfelkern: jobs that pruneMacLaunchd takes out and an Intel root needs.
package main

import (
	"fmt"
	"os"
	"path/filepath"
	"reflect"

	"github.com/blacktop/go-plist"
)

// The daemons that an Intel root keeps. The value is the key of the job in the cache of
// launchd, which is also the path of its file.
//
// mobileassetd downloads assets. Xcode gets a simulator runtime through it
// (xcodebuild -downloadPlatform iOS). Without the daemon the download fails at once.
var intelKeptDaemons = map[string]string{
	"com.apple.mobileassetd": "/System/Library/LaunchDaemons/com.apple.mobileassetd.plist",
}

// The agents that an Intel root does not run. The value is the key of the job in the cache
// of launchd, which is also the path of its file.
//
// Each one ends at its start, because the daemon of its hardware does not run
// (macDisabledDaemons: wifid, bluetoothd). A client calls its Mach service again, and launchd
// starts it every 10 seconds without end.
var intelDisabledAgents = map[string]string{
	"com.apple.wifi.WiFiAgent":        "/System/Library/LaunchAgents/com.apple.wifi.WiFiAgent.plist",
	"com.apple.BTServer.cloudpairing": "/System/Library/LaunchAgents/com.apple.cloudpaird.plist",
}

// Apfelkern: heard retries the hearing accessory service continuously if its
// provider (normally cloudpaird) is missing. Keep the agent when another job
// offers this service. Normal speaker and microphone jobs are independent.
const hearingAgent = "/System/Library/LaunchAgents/com.apple.accessibility.heard.plist"
const hearingService = "com.apple.HearingModeService"

func hasMachProvider(jobs map[string]any, name string) bool {
	for _, item := range jobs {
		job, _ := item.(map[string]any)
		services, _ := job["MachServices"].(map[string]any)
		if value, ok := services[name]; ok && value != false {
			return true
		}
	}
	return false
}

// The jobs that get their XPC activities back. The value is the key of the job in the cache
// of launchd, which is also the path of its file.
//
// pruneMacLaunchd takes LaunchEvents out of each agent outside macCoreAgents, and with it
// the com.apple.xpc.activity events, the criteria of the background activities of the job.
// diagnostics_agent registers its activity com.apple.osanalytics.submissions.submit with
// XPC_ACTIVITY_CHECK_IN, which asks for these criteria, and reads them with no test for
// NULL. libxpc then stopped it (_xpc_api_misuse) in each boot. Only the activity events come
// back, so the job still starts on demand, or when its activity is due.
var intelActivityJobs = map[string]string{
	"com.apple.diagnostics_agent": "/System/Library/LaunchAgents/com.apple.diagnostics_agent.plist",
}

const xpcActivityEvents = "com.apple.xpc.activity"

// withActivities sets the com.apple.xpc.activity events of `from` in `job`. It returns
// whether `job` changed.
func withActivities(job, from map[string]any) bool {
	fromEvents, _ := from["LaunchEvents"].(map[string]any)
	activities, ok := fromEvents[xpcActivityEvents]
	if !ok {
		return false
	}
	events, _ := job["LaunchEvents"].(map[string]any)
	if events == nil {
		events = map[string]any{}
	}
	if _, have := events[xpcActivityEvents]; have {
		return false
	}
	events[xpcActivityEvents] = activities
	job["LaunchEvents"] = events
	return true
}

// keepIntelJobs puts the jobs of intelKeptDaemons back: into the cache of launchd from the
// copy that pruneMacLaunchd kept, and into the folder of the job files. It takes the jobs of
// intelDisabledAgents out of both, and gives the jobs of intelActivityJobs their XPC
// activities back in both. A second run changes nothing.
func keepIntelJobs(root string) error {
	return reconcileIntelJobs(root, allIntelJobs)
}

type intelJobScope int

const (
	allIntelJobs intelJobScope = iota
	onlyIntelHearing
	onlyIntelPower
)

const powerJob = "/System/Library/LaunchDaemons/com.apple.powerd.plist"
const powerProgram = "/System/Library/CoreServices/powerd.bundle/powerd"

// Apfelkern: the guest power manager owns the Mach services required by
// IOPMAssertionCreateWithName. Leave alternate providers and custom jobs
// alone. The optional service is absent from some firmware versions.
func checkIntelPower(root string, origJobs, jobs map[string]any) error {
	job, _ := origJobs[powerJob].(map[string]any)
	services, _ := job["MachServices"].(map[string]any)
	if job["Label"] != "com.apple.powerd" || job["Program"] != powerProgram ||
		services["com.apple.PowerManagement.control"] != true || services["com.apple.iokit.powerdxpc"] != true {
		return fmt.Errorf("stock powerd job or services missing")
	}
	info, err := os.Lstat(filepath.Join(root, powerProgram))
	if err != nil || !info.Mode().IsRegular() || info.Mode().Perm()&0o111 == 0 {
		return fmt.Errorf("stock powerd executable unavailable")
	}
	for key, raw := range jobs {
		if key == powerJob {
			if !reflect.DeepEqual(raw, job) {
				return fmt.Errorf("existing powerd job differs")
			}
			continue
		}
		other, _ := raw.(map[string]any)
		registered, _ := other["MachServices"].(map[string]any)
		for name := range services {
			if value, ok := registered[name]; ok && value != false {
				return fmt.Errorf("existing provider for %s", name)
			}
		}
		if other["Label"] == "com.apple.powerd" {
			return fmt.Errorf("duplicate powerd label")
		}
	}
	file := filepath.Join(root, powerJob)
	st, err := os.Lstat(file)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil || !st.Mode().IsRegular() {
		return fmt.Errorf("unexpected powerd job file")
	}
	var existing map[string]any
	b, err := os.ReadFile(file)
	if err != nil {
		return err
	}
	if _, err := plist.Unmarshal(b, &existing); err != nil || !reflect.DeepEqual(existing, job) {
		return fmt.Errorf("existing powerd file differs")
	}
	return nil
}

// A one-job update on an existing desktop leaves unrelated launchd jobs,
// registry, storage and user settings alone.
func reconcileIntelJobs(root string, scope intelJobScope) error {
	keep, disable, activities := intelKeptDaemons, intelDisabledAgents, intelActivityJobs
	if scope != allIntelJobs {
		keep, disable, activities = nil, nil, nil
	}
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	read := func(path string) (map[string]any, error) {
		raw, err := os.ReadFile(path)
		if err != nil {
			return nil, err
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			return nil, fmt.Errorf("%s: %w", path, err)
		}
		return doc, nil
	}
	orig, err := read(cachePath + ".orig")
	if os.IsNotExist(err) && scope != onlyIntelPower {
		return nil // pruneMacLaunchd did not run on this root
	}
	if err != nil {
		return err
	}
	cache, err := read(cachePath)
	if err != nil {
		return err
	}
	origJobs, _ := orig["LaunchDaemons"].(map[string]any)
	jobs, _ := cache["LaunchDaemons"].(map[string]any)
	if origJobs == nil || jobs == nil {
		return fmt.Errorf("%s has no LaunchDaemons", cachePath)
	}
	if scope != onlyIntelHearing {
		if err := checkIntelPower(root, origJobs, jobs); err == nil {
			keepJobs := map[string]string{"com.apple.powerd": powerJob}
			for label, key := range keep {
				keepJobs[label] = key
			}
			keep = keepJobs
		} else if scope == onlyIntelPower {
			return err
		}
	}
	changed := false
	for _, key := range keep {
		job, ok := origJobs[key]
		if !ok {
			continue
		}
		if _, have := jobs[key]; !have {
			jobs[key] = job
			changed = true
		}
		file := filepath.Join(root, key)
		if _, err := os.Stat(file); os.IsNotExist(err) {
			b, err := plist.Marshal(job, plist.XMLFormat)
			if err != nil {
				return err
			}
			if err := os.WriteFile(file, b, 0o444); err != nil {
				return err
			}
		}
	}
	for _, key := range disable {
		if _, have := jobs[key]; have {
			delete(jobs, key)
			changed = true
		}
		if err := os.Remove(filepath.Join(root, key)); err != nil && !os.IsNotExist(err) {
			return err
		}
	}
	if scope != onlyIntelPower && !hasMachProvider(jobs, hearingService) {
		if _, have := jobs[hearingAgent]; have {
			delete(jobs, hearingAgent)
			changed = true
		}
		if err := os.Remove(filepath.Join(root, hearingAgent)); err != nil && !os.IsNotExist(err) {
			return err
		}
	}
	for _, key := range activities {
		origJob, _ := origJobs[key].(map[string]any)
		job, _ := jobs[key].(map[string]any)
		if origJob == nil || job == nil {
			continue
		}
		if withActivities(job, origJob) {
			changed = true
		}
		file := filepath.Join(root, key)
		onDisk, err := read(file)
		if os.IsNotExist(err) {
			continue
		}
		if err != nil {
			return err
		}
		if !withActivities(onDisk, origJob) {
			continue
		}
		b, err := plist.Marshal(onDisk, plist.XMLFormat)
		if err != nil {
			return err
		}
		os.Chmod(file, 0o644)
		if err := writeFileAtomic(file, b); err != nil {
			return err
		}
		if err := os.Chmod(file, 0o444); err != nil {
			return err
		}
	}
	if !changed {
		return nil
	}
	raw, err := plist.Marshal(cache, plist.BinaryFormat)
	if err != nil {
		return err
	}
	os.Chmod(cachePath, 0o644)
	if err := writeFileAtomic(cachePath, raw); err != nil {
		return err
	}
	return os.Chmod(cachePath, 0o444)
}
