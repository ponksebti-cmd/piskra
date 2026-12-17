package main

import "fmt"

func main() {
	var xs []int
	for i := 0; i < 60_000; i++ {
		xs = append(xs, i%97)
	}
	var total int64
	for _, x := range xs {
		total += int64(x)
	}
	fmt.Println(total)
}
