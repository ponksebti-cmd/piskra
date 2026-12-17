package main

import "fmt"

func main() {
	var acc int64
	for i := 0; i < 5_000_000; i++ {
		acc = (acc + int64(i)*3) % 1_000_000_007
	}
	fmt.Println(acc)
}
