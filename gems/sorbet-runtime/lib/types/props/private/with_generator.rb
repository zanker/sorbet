# frozen_string_literal: true
# typed: false

module T::Props
  module Private
    # Generates a specialized `with` (copy-update) implementation for a subclass
    # of T::Props::Serializable.
    #
    # The default `with` round-trips through `from_hash(serialize.merge(changed))`,
    # which serialize-transforms every prop, builds two intermediate hashes, then
    # deserialize-transforms every prop again. For an eligible class we instead
    # allocate the copy directly and, prop by prop, apply the *same* SERIALIZE then
    # DESERIALIZE transforms (reusing SerializerGenerator/DeserializerGenerator
    # fragments verbatim) without materializing the intermediate hashes. Semantics
    # -- default resurrection, required_prop_missing_from_{serialize,deserialize}
    # bookkeeping and ordering, NoMethodError rescue, extra-props handling -- are
    # preserved exactly: any shape we cannot reproduce verbatim (VM serde mode,
    # overridden serialize/deserialize/from_hash/with_existing_hash, dont_store
    # props, unsafe names) falls back to the byte-identical delegating body, and at
    # runtime any input with extra props or unknown keys delegates to the original
    # `with_existing_hash(changed_props, existing_hash: self.serialize)` path.
    module WithGenerator
      CAN_USE_SYMBOL_NAME = RUBY_VERSION >= "3.3.0"

      # Body installed when the fast path is available.
      def self.generate_with(decorator, props, defaults)
        sources = fast_sources(decorator, props, defaults)
        sources ? sources.fetch(0) : delegating_with_source
      end

      # The apply half of the fast path (see fast_sources). When the fast path is
      # unavailable this is a no-op that is never invoked (the delegating `with`
      # body above never dispatches to it), but must still be a valid method so
      # eager compilation succeeds.
      def self.generate_with_apply(decorator, props, defaults)
        sources = fast_sources(decorator, props, defaults)
        sources ? sources.fetch(1) : noop_apply_source
      end

      def self.delegating_with_source
        <<~RUBY
          def __t_props_generated_with(changed_props)
            with_existing_hash(changed_props, existing_hash: self.serialize)
          end
        RUBY
      end

      def self.noop_apply_source
        <<~RUBY
          def __t_props_generated_with_apply(old, changed)
            nil
          end
        RUBY
      end

      # Whether the class's serialize/deserialize/with round-trip is exactly the
      # stock one, so the fast path can reproduce it. Mirrors the owner checks that
      # gate maybe_specialize_from_hash. Anything unproven => delegate.
      def self.eligible?(decorator, props)
        return false if T::Configuration.use_vm_prop_serde?

        cls = decorator.decorated_class
        return false unless cls.instance_method(:serialize).owner == T::Props::Serializable
        return false unless cls.instance_method(:deserialize).owner == T::Props::Serializable
        return false unless cls.instance_method(:with_existing_hash).owner == T::Props::Serializable
        return false unless cls.instance_method(:recursive_stringify_keys).owner == T::Props::Serializable
        return false unless cls.method(:from_hash).owner == T::Props::Serializable::ClassMethods
        return false unless decorator.method(:from_hash).owner == T::Props::Serializable::DecoratorMethods

        props.each_value do |rules|
          # dont_store props are skipped by both serialize and deserialize; rather
          # than reproduce that asymmetry (and the "changed key matching a
          # dont_store form is silently ignored" rule) we simply delegate.
          return false if rules[:dont_store]
        end

        true
      end

      # Returns [with_source, apply_source] for the fast path, or nil to delegate.
      # Both halves are produced together from a single eligibility decision so the
      # two lazily-defined methods can never disagree about which path is active.
      #
      # The fast path only runs when the round-trip would neither assert on a
      # missing required prop nor deserialize a nil/defaulted value -- those cases
      # (and any error raised while copying) delegate to the faithful
      # `with_existing_hash(..., existing_hash: self.serialize)` so their exact
      # messages, source-context wrapping, and T::Configuration hook firings are
      # produced by the real serialize/deserialize path rather than reproduced.
      def self.fast_sources(decorator, props, defaults)
        return nil unless eligible?(decorator, props)

        required_ivars = []
        apply_parts = []

        props.each do |prop, rules|
          # These names are already validated in validate_prop_name; re-check here
          # exactly as SerializerGenerator/DeserializerGenerator do, and delegate
          # rather than emit anything unsafe.
          prop_name = CAN_USE_SYMBOL_NAME ? prop.name : prop.to_s
          return nil unless T::Props::Decorator::SAFE_NAME.match?(prop_name)

          hash_key = rules.fetch(:serialized_form)
          return nil unless T::Props::Decorator::SAFE_NAME.match?(hash_key)

          accessor_key = rules.fetch(:accessor_key)
          ivar_name = CAN_USE_SYMBOL_NAME ? accessor_key.name : accessor_key.to_s
          return nil unless ivar_name.start_with?('@') && T::Props::Decorator::SAFE_ACCESSOR_KEY_NAME.match?(ivar_name)

          type_object = rules.fetch(:type_object)

          # A nil value on a non-fully-optional prop makes serialize(strict=true)
          # assert (log or raise, per @_required_props_missing_from_deserialize),
          # so we delegate rather than reproduce that side effect / ordering.
          required_ivars << ivar_name unless rules[:fully_optional]

          serialize_expr = T::Props::Private::SerializerGenerator.serialize_transform(type_object, '__o')
          nil_handler = T::Props::Private::DeserializerGenerator.generate_nil_handler(
            prop: prop,
            serialized_form: hash_key,
            default: defaults[prop],
            nilable_type: T::Props::Utils.optional_prop?(rules),
            raise_on_nil_write: !!rules[:raise_on_nil_write],
          )
          # The DESERIALIZE transform without its NoMethodError-rescue wrapper: on
          # any transform error we let it propagate to the fast-path safety net,
          # which delegates so the rescue/soft-assert fires exactly once, in the
          # real deserialize.
          deserialize_expr = T::Props::Private::SerdeTransform.generate(
            T::Utils::Nilable.get_underlying_type_object(type_object),
            T::Props::Private::SerdeTransform::Mode::DESERIALIZE,
            'val'
          ) || 'val'

          # `val` reconstructs the value the round-trip's merged hash would hold for
          # this prop: the (recursively-stringified) changed value when the caller
          # supplied it, otherwise the old instance's serialized value (nil only for
          # a fully-optional prop whose old ivar is nil -- required nils are
          # pre-delegated above). Then the from_hash deserialize applies to `val`.
          apply_parts << <<~RUBY
            if changed.key?(#{hash_key.inspect})
              val = changed[#{hash_key.inspect}]
            else
              __o = old.instance_variable_get(#{accessor_key.inspect})
              val = __o.nil? ? nil : #{serialize_expr}
            end
            #{ivar_name} = if val.nil?
              #{nil_handler}
            else
              #{deserialize_expr}
            end
          RUBY
        end

        required_guard =
          if required_ivars.empty?
            ''
          else
            <<~RUBY.chomp
              if #{required_ivars.map { |i| "#{i}.nil?" }.join(' || ')}
                  return with_existing_hash(changed_props, existing_hash: self.serialize)
                end
            RUBY
          end

        with_source = <<~RUBY
          def __t_props_generated_with(changed_props)
            if !changed_props.is_a?(Hash) || defined?(@_extra_props)
              return with_existing_hash(changed_props, existing_hash: self.serialize)
            end
            changed = recursive_stringify_keys(changed_props)
            __forms = self.class.decorator.prop_by_serialized_forms
            if changed.any? {|__k, __v| __v.nil? || !__forms.key?(__k)}
              return with_existing_hash(changed_props, existing_hash: self.serialize)
            end
            #{required_guard}
            __new = self.class.allocate
            begin
              __new.send(:__t_props_generated_with_apply, self, changed)
            rescue StandardError
              return with_existing_hash(changed_props, existing_hash: self.serialize)
            end
            __new
          end
        RUBY

        apply_source = <<~RUBY
          def __t_props_generated_with_apply(old, changed)
            strict = true
            #{apply_parts.join("\n\n  ")}
            nil
          end
        RUBY

        [with_source, apply_source]
      end
    end
  end
end
