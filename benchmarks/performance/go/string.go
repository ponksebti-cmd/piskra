package main

import "fmt"

func main() {
	s := ""
	for i := 0; i < 6_000; i++ {
		s += "x"
	}
	fmt.Println(len(s))
}
