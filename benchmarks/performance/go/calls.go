package main

import "fmt"

//go:noinline
func step(a int64, i int) int64 { return a + int64(i%97) }

func main() {
	var acc int64
	for i := 0; i < 300_000; i++ {
		acc = step(acc, i)
	}
	fmt.Println(acc)
}
