package main

import "fmt"

// Sieve of Eratosthenes over a dynamically grown slice.
// Mirror of benchmarks/mini_projects/prime_sieve.pis (1-based offset removed).
func main() {
	n := 120000
	prime := make([]bool, n+1)
	for i := range prime {
		prime[i] = true
	}
	prime[0] = false
	prime[1] = false
	p := 2
	for p*p <= n {
		if prime[p] {
			for m := p * p; m <= n; m += p {
				prime[m] = false
			}
		}
		p++
	}
	count, sum := 0, 0
	for i := 0; i <= n; i++ {
		if prime[i] {
			count++
			sum += i
		}
	}
	fmt.Printf("%d %d\n", count, sum)
}
