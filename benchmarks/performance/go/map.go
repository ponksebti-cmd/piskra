package main

import "fmt"

func main() {
	m := map[string]int{"v": 7}
	var total int64
	for i := 0; i < 500_000; i++ {
		total += int64(m["v"])
	}
	fmt.Println(total)
}
