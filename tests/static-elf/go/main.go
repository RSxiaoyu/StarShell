// Command staticgate is a static-link / in-process-ELF-loader probe for StarShell.
//
// It is deliberately built without cgo so the resulting Linux/arm64 binary is
// genuinely static: ET_EXEC, no PT_INTERP. The program stresses goroutines,
// the Go netpoller-free syscall paths (open/read/write/unlink via runtime
// internal syscalls), procfs, and signal delivery - exactly the runtime
// features that a "svc #0" site rewrite in the guest loader must support.
//
// Build: see build.ps1 in this directory.
package main

import (
	"fmt"
	"os"
	"os/signal"
	"runtime"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	workers    = 16
	iterations = 50
)

func main() {
	// Concurrency bisect modes used while bringing up the syscall gate.
	if len(os.Args) > 1 {
		switch os.Args[1] {
		case "simple":
			for i := 0; i < 200; i++ {
				if _, err := os.ReadFile("/etc/os-release"); err != nil {
					fmt.Printf("SIMPLE_FAIL iter=%d %v\n", i, err)
					os.Exit(1)
				}
			}
			fmt.Println("SIMPLE_OK 200 reads")
			os.Exit(0)
		case "goro":
			var wg sync.WaitGroup
			var bad int64
			for w := 0; w < 8; w++ {
				wg.Add(1)
				go func() {
					defer wg.Done()
					for i := 0; i < 50; i++ {
						if _, err := os.ReadFile("/etc/os-release"); err != nil {
							atomic.AddInt64(&bad, 1)
						}
					}
				}()
			}
			wg.Wait()
			fmt.Printf("GORO_DONE bad=%d\n", bad)
			if bad != 0 {
				os.Exit(1)
			}
			os.Exit(0)
		case "busy":
			var wg sync.WaitGroup
			for w := 0; w < 8; w++ {
				wg.Add(1)
				go func() {
					defer wg.Done()
					x := uint64(0)
					for i := 0; i < 200000; i++ {
						x += uint64(i) * 3
						if x%4096 == 0 {
							runtime.Gosched()
						}
					}
					_ = x
				}()
			}
			wg.Wait()
			fmt.Println("BUSY_DONE")
			os.Exit(0)
		case "pid":
			var wg sync.WaitGroup
			var bad int64
			for w := 0; w < 8; w++ {
				wg.Add(1)
				go func() {
					defer wg.Done()
					for i := 0; i < 2000; i++ {
						if got := os.Getpid(); got <= 0 {
							atomic.AddInt64(&bad, 1)
						}
					}
				}()
			}
			wg.Wait()
			fmt.Printf("PID_DONE bad=%d\n", bad)
			os.Exit(0)
		case "tmp":
			var wg sync.WaitGroup
			var bad int64
			for w := 0; w < 8; w++ {
				wg.Add(1)
				go func(id int) {
					defer wg.Done()
					for i := 0; i < 50; i++ {
						f, err := os.CreateTemp("/tmp", "gst")
						if err != nil {
							atomic.AddInt64(&bad, 1)
							continue
						}
						name := f.Name()
						_, werr := f.Write([]byte("hello starshell gate\n"))
						f.Close()
						b, rerr := os.ReadFile(name)
						os.Remove(name)
						if werr != nil || rerr != nil || string(b) != "hello starshell gate\n" {
							atomic.AddInt64(&bad, 1)
						}
					}
				}(w)
			}
			wg.Wait()
			fmt.Printf("TMP_DONE bad=%d\n", bad)
			if bad != 0 {
				os.Exit(1)
			}
			os.Exit(0)
		}
	}
	// `staticgate-go env` dumps the environment and a few gate-resolved paths.
	if len(os.Args) > 1 && os.Args[1] == "env" {
		fmt.Println("ENV_SYSROOT=" + os.Getenv("STARSHELL_SYSROOT"))
		fmt.Println("ENV_FAKE_ROOT=" + os.Getenv("STARSHELL_FAKE_ROOT"))
		fmt.Println("ENV_GLIBC_DIR=" + os.Getenv("STARSHELL_GLIBC_DIR"))
		fmt.Println("ENV_TRACE=" + os.Getenv("STARSHELL_STATIC_GATE_TRACE"))
		for _, p := range []string{"/etc/os-release", "/etc/ld.so.cache", "/usr/bin/true"} {
			if _, err := os.Stat(p); err != nil {
				fmt.Printf("STAT %s: %v\n", p, err)
			} else {
				fmt.Printf("STAT %s: ok\n", p)
			}
		}
		if b, err := os.ReadFile("/etc/os-release"); err != nil {
			fmt.Printf("READ /etc/os-release: %v\n", err)
		} else {
			fmt.Printf("READ /etc/os-release: %d bytes\n", len(b))
		}
		if f, err := os.OpenFile("/proc/self/mem", os.O_RDONLY, 0); err == nil {
			for _, addr := range []int64{0x1d0dc, 0x8de1c, 0x9d3dc, 0xb0000} {
				buf := make([]byte, 4)
				n, err := f.ReadAt(buf, addr)
				fmt.Printf("MEM %#x: %x n=%d err=%v\n", addr, buf, n, err)
			}
			for _, addr := range []int64{0x200000, 0x200040, 0x200900} {
				buf := make([]byte, 8)
				n, err := f.ReadAt(buf, addr)
				fmt.Printf("STUB %#x: %x n=%d err=%v\n", addr, buf, n, err)
			}
			f.Close()
		} else {
			fmt.Println("MEM open:", err)
		}
		os.Exit(0)
	}
	// `staticgate-go exec` proves a static guest can execve a *dynamic* guest
	// through the gate's execve hook: the process image is replaced by /usr/bin/true.
	if len(os.Args) > 1 && os.Args[1] == "exec" {
		argv := []string{"/usr/bin/true"}
		if err := syscall.Exec("/usr/bin/true", argv, os.Environ()); err != nil {
			fmt.Fprintf(os.Stderr, "GO_EXEC_FAIL %v\n", err)
			os.Exit(1)
		}
	}
	if len(os.Args) > 1 && os.Args[1] == "pidinfo" {
		st, _ := os.ReadFile("/proc/self/stat")
		ln, _ := os.Readlink("/proc/self")
		if len(st) > 60 { st = st[:60] }
		fmt.Printf("PIDINFO pid=%d ppid=%d self=%s stat=%s\n", os.Getpid(), os.Getppid(), ln, string(st))
		os.Exit(0)
	}
	if len(os.Args) > 1 && os.Args[1] == "sig" {
		ch := make(chan os.Signal, 2)
		signal.Notify(ch, syscall.SIGTERM, syscall.SIGINT)
		fmt.Printf("SIG_PID=%d PPID=%d\n", os.Getpid(), os.Getppid())
		time.Sleep(300 * time.Millisecond)
		err0 := syscall.Kill(os.Getpid(), 0)
		fmt.Printf("SIG_PROBE err=%v\n", err0)
		err := syscall.Kill(os.Getpid(), syscall.SIGTERM)
		fmt.Printf("SIG_KILL err=%v\n", err)
		select {
		case got := <-ch:
			fmt.Printf("SIG_OK got=%v\n", got)
			os.Exit(0)
		case <-time.After(5 * time.Second):
			fmt.Printf("SIG_TIMEOUT\n")
			os.Exit(2)
		}
	}
	noSig := len(os.Args) > 1 && os.Args[1] == "nosig"

	runtime.GOMAXPROCS(8)
	fmt.Printf("GO_STATIC_OK pid=%d go=%s\n", os.Getpid(), runtime.Version())

	// Install handlers before anything can signal us, and buffer so delivery
	// never blocks. signal.Notify also turns off the default kill action for
	// SIGTERM/SIGINT, which is what lets us keep running after the self-kill.
	sigCh := make(chan os.Signal, 4)
	signal.Notify(sigCh, syscall.SIGTERM, syscall.SIGINT)
	defer signal.Stop(sigCh)
	_ = noSig

	var okCount, errCount int64
	errCh := make(chan error, workers*iterations+8)

	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				if err := stressRound(id, i); err != nil {
					atomic.AddInt64(&errCount, 1)
					errCh <- fmt.Errorf("worker %d iter %d: %w", id, i, err)
					continue
				}
				atomic.AddInt64(&okCount, 1)
			}
		}(w)
	}
	wg.Wait()
	close(errCh)

	var firstErr error
	for err := range errCh {
		if firstErr == nil {
			firstErr = err
		}
		fmt.Fprintf(os.Stderr, "GO_ERROR %v\n", err)
	}

	// Prove signal delivery works. This runs only after every worker has
	// finished, so a delayed SIGTERM can never race normal completion. Each
	// wait has its own hard 5s bound; a missing or wrong signal is a failure.
	signalOK := 0
	_ = noSig
	if !noSig {
	for _, tc := range []struct {
		name string
		sig  syscall.Signal
	}{
		{"SIGTERM", syscall.SIGTERM},
		{"SIGINT", syscall.SIGINT},
	} {
		go func(s syscall.Signal) {
			time.Sleep(300 * time.Millisecond)
			// Best effort: if this fails the select below times out and we
			// report the failure instead of hanging.
			_ = syscall.Kill(os.Getpid(), s)
		}(tc.sig)

		select {
		case got := <-sigCh:
			if got != tc.sig {
				errCount++
				if firstErr == nil {
					firstErr = fmt.Errorf("want %s got %v", tc.name, got)
				}
				fmt.Fprintf(os.Stderr, "GO_SIGNAL_FAIL want=%s got=%v\n", tc.name, got)
				continue
			}
			signalOK++
			fmt.Printf("GO_SIGNAL_OK sig=%s caught=%v\n", tc.name, got)
		case <-time.After(5 * time.Second):
			errCount++
			if firstErr == nil {
				firstErr = fmt.Errorf("timeout waiting for %s", tc.name)
			}
			fmt.Fprintf(os.Stderr, "GO_SIGNAL_TIMEOUT sig=%s\n", tc.name)
		}
	}
	}

	fmt.Printf("GO_STRESS_DONE ok=%d errors=%d\n", okCount, errCount)
	if firstErr != nil || (!noSig && signalOK != 2) || errCount != 0 {
		if firstErr != nil {
			fmt.Fprintf(os.Stderr, "GO_STATIC_FAIL %v\n", firstErr)
		}
		os.Exit(1)
	}
	os.Exit(0)
}

// stressRound exercises one worker iteration: procfs reads, a /tmp temp file
// create/write/read/verify/remove cycle, and the goroutine scheduler.
func stressRound(id, iter int) error {
	osr, err := os.ReadFile("/etc/os-release")
	if err != nil {
		return fmt.Errorf("read /etc/os-release: %w", err)
	}
	if len(osr) == 0 {
		return fmt.Errorf("empty /etc/os-release")
	}

	f, err := os.CreateTemp("/tmp", "staticgate-go-*")
	if err != nil {
		return fmt.Errorf("create temp: %w", err)
	}
	name := f.Name()
	defer func() {
		_ = f.Close()
		_ = os.Remove(name)
	}()

	want := fmt.Sprintf("pid=%d worker=%d iter=%d payload=staticgate\n", os.Getpid(), id, iter)
	if _, err := f.WriteString(want); err != nil {
		return fmt.Errorf("write %s: %w", name, err)
	}
	if err := f.Sync(); err != nil {
		return fmt.Errorf("fsync %s: %w", name, err)
	}
	if err := f.Close(); err != nil {
		return fmt.Errorf("close %s: %w", name, err)
	}

	got, err := os.ReadFile(name)
	if err != nil {
		return fmt.Errorf("read back %s: %w", name, err)
	}
	if string(got) != want {
		return fmt.Errorf("content mismatch %s: got %q want %q", name, got, want)
	}

	// Procfs is read-heavy on purpose: these files are generated by the
	// kernel per read, so they exercise many distinct syscall returns.
	if _, err := os.ReadFile("/proc/self/stat"); err != nil {
		return fmt.Errorf("read /proc/self/stat: %w", err)
	}
	maps, err := os.ReadFile("/proc/self/maps")
	if err != nil {
		return fmt.Errorf("read /proc/self/maps: %w", err)
	}
	if len(maps) == 0 {
		return fmt.Errorf("empty /proc/self/maps")
	}

	if err := os.Remove(name); err != nil {
		return fmt.Errorf("remove %s: %w", name, err)
	}
	if _, err := os.Stat(name); !os.IsNotExist(err) {
		return fmt.Errorf("temp file %s still present after remove", name)
	}
	return nil
}