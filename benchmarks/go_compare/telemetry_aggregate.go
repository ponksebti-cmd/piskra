package main

import "fmt"

// Categorical telemetry aggregation: dynamic string-key map updates.
// Mirror of benchmarks/mini_projects/telemetry_aggregate.pis.
func main() {
	regions := []string{
		"north", "south", "east", "west",
		"north-east", "north-west", "south-east", "south-west",
		"central", "coastal", "rural", "urban",
	}
	const n = 240000
	counts := make(map[string]int)
	weighted := 0
	for i := 0; i < n; i++ {
		word := regions[i%12]
		counts[word]++
		weighted += (i % 97) + 1
	}
	checksum := 0
	for k, v := range counts {
		checksum += v * (len(k) + 1)
	}
	fmt.Printf("%d %d %d %d\n", n, len(counts), weighted, checksum)
}
