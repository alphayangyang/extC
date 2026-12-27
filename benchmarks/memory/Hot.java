class Hot {
    public static void main(String[] args) {
        String[] input = java.util.Arrays.copyOfRange(args, 1, args.length);
        for (int i = 0; i < 4; i++) {
            long start = System.nanoTime();
            switch (args[0]) {
                case "promote": promote.main(input); break;
                case "sizeratio": sizeratio.main(input); break;
                case "chase": chase.main(input); break;
                case "cycleratio": cycleratio.main(input); break;
                default: throw new IllegalArgumentException(args[0]);
            }
            System.err.println("MS " + (System.nanoTime() - start) / 1e6);
        }
    }
}
