#!/usr/bin/env python3
"""
Non-bootstrap PWCET calculation for RTAS 26 Execution Time Data

This script calculates the Probabilistic Worst-Case Execution Time (pWCET)
for a given confidence interval using a non-bootstrap approach.
"""

import numpy as np
import os
import glob
import csv
import pandas as pd

def calculate_pwcet(data, confidence=95, pwcet_exp=5):
    """
    Calculate the Probabilistic Worst-Case Execution Time (pWCET)
    for a given confidence interval using a non-bootstrap approach.
    """
    n_bootstrap = 1000
    sample_means = np.zeros(n_bootstrap)
    sample_wcets = np.zeros(n_bootstrap)

    # Make sure we can get pwcet containment from sample size
    n_samples = data.size
    # print(10**pwcet_exp)
    assert(n_samples >= 10**pwcet_exp)

    # Generate bootstrap samples
    for i in range(n_bootstrap):
        # Sample with replacement
        indices = np.random.randint(0, n_samples, size=n_samples)
        # print(indices.size)
        bootstrap = data[indices]
        # print(bootstrap.size)
        sample_means[i] = bootstrap.mean()
        sample_wcets[i] = np.percentile(bootstrap, (1-10**(-pwcet_exp))*100)

    # Get confidence intervals
    acet_lower, acet_upper = np.percentile(sample_means, [50-confidence/2, 50+confidence/2])
    pwcet_lower, wcet_upper = np.percentile(sample_wcets, [50-confidence/2, 50+confidence/2])

    return acet_lower, acet_upper, pwcet_lower, wcet_upper

def process_all_csv_files(input_folder="final_data_raw_files", output_folder="nonbootstrap_results", confidence=95, pwcet_exp=4):
    """
    Process all CSV files in the input folder and generate corresponding results CSV files.
    
    Args:
        input_folder: Path to folder containing input CSV files
        output_folder: Path to folder where output CSV files will be saved
        confidence: Confidence level for the analysis (default: 95)
        pwcet_exp: PWCET exponent (default: 4)
    """
    # Create output folder if it doesn't exist
    os.makedirs(output_folder, exist_ok=True)
    
    # Get all CSV files in the input folder
    csv_files = glob.glob(os.path.join(input_folder, "*.csv"))
    
    # Filter out summary files (files with "summary" in the name)
    csv_files = [f for f in csv_files if "summary" not in os.path.basename(f).lower()]
    
    print(f"Found {len(csv_files)} CSV files to process")
    
    # Process each CSV file
    for csv_file in csv_files:
        try:
            print(f"Processing: {os.path.basename(csv_file)}")
            
            # Load data
            data = np.loadtxt(csv_file)
            print(f"  Data size: {data.size}")
            
            # Check if we have enough samples
            if data.size < 10**pwcet_exp:
                print(f"  Warning: Not enough samples ({data.size} < {10**pwcet_exp}). Skipping.")
                continue
            
            # Calculate PWCET
            acet_lower, acet_upper, pwcet_lower, wcet_upper = calculate_pwcet(data, confidence, pwcet_exp)
            
            # Create output filename
            base_name = os.path.splitext(os.path.basename(csv_file))[0]
            output_file = os.path.join(output_folder, f"{base_name}_nonbootstrap_results.csv")
            
            # Write results to CSV
            with open(output_file, 'w', newline='') as f:
                writer = csv.writer(f)
                writer.writerow(['Metric', 'Lower_Bound', 'Upper_Bound'])
                writer.writerow(['ACET', f"{acet_lower:.6f}", f"{acet_upper:.6f}"])
                writer.writerow(['PWCET', f"{pwcet_lower:.6f}", f"{wcet_upper:.6f}"])
                writer.writerow(['', '', ''])  # Empty row
                writer.writerow(['Parameters', '', ''])
                writer.writerow(['Confidence', f"{confidence}%", ''])
                writer.writerow(['PWCET_Exponent', str(pwcet_exp), ''])
                writer.writerow(['Sample_Size', str(data.size), ''])
                writer.writerow(['Bootstrap_Iterations', '1000', ''])
            
            print(f"  Results saved to: {output_file}")
            print(f"  ACET: {acet_lower:.6f} - {acet_upper:.6f}")
            print(f"  PWCET: {pwcet_lower:.6f} - {wcet_upper:.6f}")
            print()
            
        except Exception as e:
            print(f"  Error processing {os.path.basename(csv_file)}: {str(e)}")
            continue
    
    print("Processing complete!")

if __name__ == "__main__":
    # Process all CSV files in the final_data_raw_files folder
    process_all_csv_files()