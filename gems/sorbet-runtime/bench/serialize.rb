# frozen_string_literal: true
# typed: true

require 'benchmark'

require_relative '../lib/sorbet-runtime'

module SorbetBenchmarks
  module Serialize
    class Example
      include T::Props::Serializable

      class Subdoc
        include T::Props::Serializable
        prop :prop, String
      end

      prop :prop1, T.nilable(Integer)
      prop :prop2, Integer, default: 0
      prop :prop3, Integer
      prop :prop4, T::Array[Integer]
      prop :prop5, T::Array[Integer], default: []
      prop :prop6, T::Hash[String, Integer]
      prop :prop7, T::Hash[String, Integer], default: {}
      prop :prop8, T.nilable(Subdoc)
      prop :prop9, T::Array[Subdoc], default: []
      prop :prop10, T::Hash[String, Subdoc], default: {}
    end

    def self.time_serialize(label, instance)
      100_000.times do
        instance.serialize
      end

      result = Benchmark.measure do
        1_000_000.times do
          instance.serialize
        end
      end

      puts "T::Props#serialize, #{label} (μs/iter):"
      puts result
    end

    def self.count_allocations(label, instance)
      GC.start
      GC.disable
      before_alloc = GC.stat(:total_allocated_objects)

      100_000.times do
        instance.serialize
      end

      after_alloc = GC.stat(:total_allocated_objects)
      GC.enable

      puts "Allocations per serialize, #{label}: #{(after_alloc - before_alloc) / 100_000}"
    end

    def self.run
      mostly_nil_input = {
        'prop3' => 0,
        'prop4' => [],
        'prop6' => {},
      }
      mostly_nil = Example.from_hash(mostly_nil_input)

      all_set_input = {
        'prop1' => 0,
        'prop2' => 0,
        'prop3' => 0,
        'prop4' => [1, 2, 3],
        'prop5' => [1, 2, 3],
        'prop6' => {'foo' => 1, 'bar' => 2},
        'prop7' => {'foo' => 1, 'bar' => 2},
        'prop8' => {'prop' => ''},
        'prop9' => [{'prop' => ''}, {'prop' => ''}],
        'prop10' => {'foo' => {'prop' => ''}, 'bar' => {'prop' => ''}},
      }
      all_set = Example.from_hash(all_set_input)

      time_serialize('mostly nil', mostly_nil)
      time_serialize('all props set', all_set)

      count_allocations('mostly nil', mostly_nil)
      count_allocations('all props set', all_set)
    end
  end
end
