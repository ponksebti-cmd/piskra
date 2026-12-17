package main

import (
	"fmt"
	"os"
	"sync"
)

const (
	jobs       = 4
	iterations = 2_000_001
	modulus    = 1_000_000_007
)

func work(seed int64) int64 {
	var acc int64
	for i := int64(1); i <= iterations; i++ {
		acc = (acc + (i+seed)*3) % modulus
	}
	return acc
}

func main() {
	var total int64
	if len(os.Args) > 1 && os.Args[1] == "parallel" {
		var results [jobs]int64
		var wg sync.WaitGroup
		for k := 0; k < jobs; k++ {
			wg.Add(1)
			go func(index int) {
				defer wg.Done()
				results[index] = work(int64(index + 1))
			}(k)
		}
		wg.Wait()
		for _, result := range results {
			total += result
		}
	} else {
		for seed := int64(1); seed <= jobs; seed++ {
			total += work(seed)
		}
	}
	fmt.Println(total)
}
