package main

import (
	"encoding/json"
	"fmt"
	"os"
)

// JSON analytics over a shared fixture. Mirror of json_analytics.pis.
// Usage: json_analytics <path-to-fixture.json>
type Row struct {
	Amount int  `json:"amount"`
	Active bool `json:"active"`
}

func main() {
	data, err := os.ReadFile(os.Args[1])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	var rows []Row
	if err := json.Unmarshal(data, &rows); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	amount := 0
	active := 0
	for _, r := range rows {
		amount += r.Amount
		if r.Active {
			active++
		}
	}
	fmt.Printf("%d %d %d\n", len(rows), amount, active)
}
