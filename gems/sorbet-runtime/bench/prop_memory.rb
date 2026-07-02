# frozen_string_literal: true
# typed: true

require_relative '../lib/sorbet-runtime'

module SorbetBenchmarks
  module PropMemory
    class Subdoc < T::Struct
      prop :prop, String
    end

    # Byte-identical shape to the ten-prop T::Struct in bench/prop_definition.rb,
    # kept in sync there so this stays the same "one class definition" workload.
    def self.define_ten_prop_class
      cls = Class.new(T::Struct) do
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
      cls.decorator.eagerly_define_lazy_methods!
      cls
    end

    def self.run
      parent = Class.new do
        include T::Props::Serializable

        prop :prop1, T.nilable(Integer)
        prop :prop2, Integer, default: 0
        prop :prop3, Integer
        prop :prop4, T::Array[Integer]
        prop :prop5, T::Array[Integer], default: []
        prop :prop6, T::Hash[String, Integer]
        prop :prop7, T::Hash[String, Integer], default: {}
        prop :prop8, T.nilable(String)
        prop :prop9, T::Array[String], default: []
        prop :prop10, T::Hash[String, String], default: {}
      end

      # Warm the compiled-source module cache and type pools so the measured
      # sections below only pay for steady-state class definition, not
      # one-time setup (T::Private::Methods signature caches, etc).
      100.times do
        define_ten_prop_class
        Class.new(parent)
      end

      # --- Allocations per definition ---
      GC.disable
      before = GC.stat(:total_allocated_objects)
      100.times { define_ten_prop_class }
      after = GC.stat(:total_allocated_objects)
      puts "Allocations per 10-prop T::Struct definition: #{(after - before) / 100}"

      before = GC.stat(:total_allocated_objects)
      100.times { Class.new(parent) }
      after = GC.stat(:total_allocated_objects)
      puts "Allocations per subclass of a 10-prop Serializable: #{(after - before) / 100}"
      GC.enable

      # --- Retained heap slots per definition ---
      # Force full GC cycles before and after populating `keep` so the delta
      # reflects only what the new classes hold live, not collectible garbage
      # left over from warmup/allocation measurement above.
      keep = []
      4.times { GC.start }
      live_before = GC.stat(:heap_live_slots)
      200.times { keep << define_ten_prop_class }
      4.times { GC.start }
      live_after = GC.stat(:heap_live_slots)
      puts "Allocations (retained heap slots) per 10-prop T::Struct: " \
        "#{((live_after - live_before) / 200.0).round}"
      keep.clear

      4.times { GC.start }
      live_before = GC.stat(:heap_live_slots)
      200.times { keep << Class.new(parent) }
      4.times { GC.start }
      live_after = GC.stat(:heap_live_slots)
      puts "Allocations (retained heap slots) per subclass of a 10-prop Serializable: " \
        "#{((live_after - live_before) / 200.0).round}"
      keep.clear
    end
  end
end
